/*
 * mp3.c - the MP3 decoder: MPEG-1, MPEG-2 and MPEG-2.5 audio Layer III,
 * written from the standard, in fixed point.
 *
 * AN MP3 FILE is a row of FRAMES, each starting with a 32-bit header
 * (11 sync bits, version, layer, bitrate, sample rate, padding, channel
 * mode). A frame holds 1152 samples per channel (MPEG-1) or 576 (MPEG-2
 * and 2.5, the "low sampling frequency" extensions), as two or one
 * GRANULES of 576. After the header come the SIDE INFORMATION (how each
 * granule of each channel is coded) and the MAIN DATA (scale factors and
 * Huffman-coded spectrum). Main data need not sit in its own frame: the
 * "bit reservoir" lets a frame that needs few bits leave room that a
 * later, harder frame uses - main_data_begin says how many bytes back
 * its data starts.
 *
 * DECODING A GRANULE OF ONE CHANNEL (each step its own function below):
 *   1. scale factors   per band, how much louder the band is
 *   2. Huffman         576 frequency lines as integers: pairs of values
 *                      from one of 32 tables in three regions, then
 *                      quadruples of -1/0/1 ("count1"), then zeros
 *   3. requantize      line = sign * |value|^(4/3) * 2^(gain / 4), the gain
 *                      made of the global gain, the band's scale factor
 *                      and (short blocks) the window's sub-block gain
 *   4. stereo          mid/side (L = (M + S) / sqrt 2) and intensity
 *                      stereo (one channel plus a left/right ratio per
 *                      band) are undone, for both channels together
 *   5. reorder         short blocks come band by band; the IMDCT wants
 *                      them window by window
 *   6. alias reduction butterflies between neighbouring subbands, undoing
 *                      what the encoder did to sharpen its filter bank
 *   7. IMDCT           each of the 32 subbands: 18 lines become 36 time
 *                      samples (or 3 x 12 for short blocks, which follow
 *                      a sharp attack better), windowed, and overlapped
 *                      with the previous granule's second half
 *   8. synthesis       the polyphase filter bank: 32 subband samples at
 *                      a time become 32 output samples (a 64-point
 *                      cosine transform into a 1024-sample history, then
 *                      a 512-tap window)
 *
 * FIXED POINT: lines and samples are Q24 (x / 2^24, so 1.0 is full
 * scale and there is room up to +-128); the cosines and windows are Q28.
 * Every product is 64 bits, and every stage clips its results to +-16.0,
 * far beyond any real music but small enough that no sum of a damaged
 * frame can overflow.
 *
 * THE FIRST FRAME may be a Xing/Info header (from LAME and others)
 * instead of sound: the number of frames (so the duration is known for
 * VBR files), a table of contents for seeking, and LAME's encoder delay
 * and padding - the samples the encoder added at both ends, which we
 * drop so that albums play gaplessly.
 *
 * SEEKING: frames differ in size (VBR) and nothing in a frame says
 * which it is, so we keep an index - where every 16th frame starts - as
 * the stream is read. A seek inside what we have read is exact; one
 * past it walks the frame headers on (2 MiB at most, then it estimates
 * from the Xing table of contents, as every player does).
 *
 * DAMAGE: a frame whose header doesn't match the stream, that is cut
 * short, or whose main data starts before what the reservoir holds, is
 * skipped (it plays as silence, in time); we search on for the next
 * header. Huffman decoding stops at the granule's bit count whatever the
 * data says.
 */
#include "core.h"
#include "mp3_tables.h"

#define FRAC        24                      /* lines and samples: Q24        */
#define CBITS       28                      /* coefficients: Q28             */
#define LIMIT       (1 << 28)               /* +-16.0 in Q24                 */
#define RES_CAP     4096                    /* bit reservoir + one frame     */
#define RES_PAD     16
#define DECODER_DELAY 529                   /* samples, see mp3_open        */
#define INDEX_STEP  16                      /* frames between index points  */
#define WALK_BUDGET (2u << 20)              /* bytes a seek may read ahead   */

/* --------------------------------------------------- double precision -- */
/* Only for the tables, once. */

#define dsin music_sin
#define dcos music_cos

static double dsqrt(double x)
{
    if (x <= 0)
        return 0;
    double r = x > 1 ? x : 1;
    for (int i = 0; i < 60; i++)
        r = 0.5 * (r + x / r);
    return r;
}

static double dcbrt(double x)
{
    if (x <= 0)
        return 0;
    double r = x > 1 ? x / 3 : 1;
    for (int i = 0; i < 100; i++)
        r = r - (r * r * r - x) / (3 * r * r);
    return r;
}

static int32_t q28(double v)
{
    return (int32_t)(v * (1 << CBITS) + (v < 0 ? -0.5 : 0.5));
}

/* --------------------------------------------------------- the tables -- */

/* A Huffman table as lookup tables: index with the next `bits` bits;
 * a leaf says the length and the value, a link the next table. */
#define LEAF        0x80000000u
struct huff_lut {
    uint32_t *e;
    uint8_t   bits;
};

static struct huff_lut luts[34];
static uint32_t pow43_mant[8207];           /* i^(4/3) = mant * 2^(exp - 30) */
static int8_t   pow43_exp[8207];
static int32_t  root4[4];                   /* 2^(f/4), Q30                 */
static int32_t  imdct_cos18[18][18];        /* DCT-IV of 18                  */
static int32_t  imdct_cos6[6][6];           /* DCT-IV of 6                   */
static int32_t  win_long[4][36];            /* block types 0, 1, (2), 3      */
static int32_t  win_short[12];
static int32_t  alias_cs[8], alias_ca[8];
static int32_t  synth_window[512];
static int32_t  dct_cos[32][16];            /* the synthesis DCT, by stage   */
static int32_t  is_ratio[7][2];             /* MPEG-1 intensity: L, R        */
static int32_t  is_lsf[2][32];              /* MPEG-2 intensity: io^k        */
static int32_t  inv_sqrt2;
static bool     tables_ready, tables_failed;

struct lut_builder {
    uint32_t *e;
    size_t    used, cap;
};

static long lut_make(struct lut_builder *b, const struct mp3_huff_source *src, int count,
                     uint32_t prefix, int plen, int bits)
{
    size_t need = (size_t)1 << bits;
    if (b->used + need > b->cap) {
        size_t cap = (b->used + need) * 2;
        uint32_t *e = realloc(b->e, cap * sizeof *e);
        if (e == NULL)
            return -1;
        b->e = e;
        b->cap = cap;
    }
    size_t base = b->used;
    b->used += need;
    memset(b->e + base, 0, need * sizeof *b->e);
    uint8_t deepest[256];
    memset(deepest, 0, sizeof deepest);
    for (int s = 0; s < count; s++) {
        int len = src->len[s];
        if (len <= plen || len > 24 || (src->code[s] >> (len - plen)) != prefix)
            continue;
        int rem = len - plen;
        uint32_t tail = src->code[s] & ((1u << rem) - 1);
        if (rem <= bits) {
            uint32_t first = tail << (bits - rem);
            for (uint32_t k = 0; k < (1u << (bits - rem)); k++)
                b->e[base + first + k] = LEAF | (uint32_t)rem << 16 | (uint32_t)s;
        } else {
            uint32_t idx = tail >> (rem - bits);
            if (rem - bits > deepest[idx])
                deepest[idx] = (uint8_t)(rem - bits);
        }
    }
    for (uint32_t idx = 0; idx < need; idx++) {
        if (deepest[idx] == 0)
            continue;
        int sub = deepest[idx] < 8 ? deepest[idx] : 8;
        long off = lut_make(b, src, count, prefix << bits | idx, plen + bits, sub);
        if (off < 0 || off > 0xFFFF)
            return -1;
        b->e[base + idx] = (uint32_t)sub << 16 | (uint32_t)off;
    }
    return (long)base;
}

static bool make_luts(void)
{
    for (int t = 0; t < 34; t++) {
        const struct mp3_huff_source *src = &mp3_huff_sources[t];
        if (src->code == NULL)
            continue;
        int count = src->size ? src->size * src->size : 16, longest = 0;
        for (int s = 0; s < count; s++)
            if (src->len[s] > longest)
                longest = src->len[s];
        struct lut_builder b = { NULL, 0, 0 };
        int bits = longest < 8 ? longest : 8;
        if (lut_make(&b, src, count, 0, 0, bits) != 0) {
            free(b.e);
            return false;
        }
        luts[t].e = b.e;
        luts[t].bits = (uint8_t)bits;
    }
    return true;
}

static void make_tables(void)
{
    const double pi = 3.14159265358979323846;
    tables_ready = true;
    if (!make_luts()) {
        tables_failed = true;
        return;
    }
    for (int i = 1; i < 8207; i++) {
        double v = i * dcbrt(i);
        int e = 0;
        while (v >= 2.0) {
            v /= 2;
            e++;
        }
        pow43_mant[i] = (uint32_t)(v * (1u << 30) + 0.5);
        if (pow43_mant[i] >= 1u << 31) {         /* rounding up to 2.0 */
            pow43_mant[i] >>= 1;
            e++;
        }
        pow43_exp[i] = (int8_t)e;
    }
    static const double roots[4] = { 1.0, 1.18920711500272106672, 1.41421356237309504880,
                                     1.68179283050742908606 };
    for (int f = 0; f < 4; f++)
        root4[f] = (int32_t)(roots[f] * (1u << 30) + 0.5);
    for (int m = 0; m < 18; m++)
        for (int k = 0; k < 18; k++)
            imdct_cos18[m][k] = q28(dcos(pi / 72 * (2 * m + 1) * (2 * k + 1)));
    for (int m = 0; m < 6; m++)
        for (int k = 0; k < 6; k++)
            imdct_cos6[m][k] = q28(dcos(pi / 24 * (2 * m + 1) * (2 * k + 1)));
    for (int i = 0; i < 36; i++) {
        double sine = dsin(pi / 36 * (i + 0.5));
        win_long[0][i] = q28(sine);
        win_long[1][i] = q28(i < 18 ? sine : i < 24 ? 1.0 : i < 30 ? dsin(pi / 12 * (i - 18 + 0.5))
                                                                 : 0.0);
        win_long[3][i] = q28(i < 6 ? 0.0 : i < 12 ? dsin(pi / 12 * (i - 6 + 0.5))
                                     : i < 18 ? 1.0 : sine);
        win_long[2][i] = win_long[0][i];
    }
    for (int i = 0; i < 12; i++)
        win_short[i] = q28(dsin(pi / 12 * (i + 0.5)));
    static const double ci[8] = { -0.6, -0.535, -0.33, -0.185, -0.095, -0.041, -0.0142, -0.0037 };
    for (int i = 0; i < 8; i++) {
        double sq = dsqrt(1.0 + ci[i] * ci[i]);
        alias_cs[i] = q28(1.0 / sq);
        alias_ca[i] = q28(ci[i] / sq);
    }
    /* D[i]: the window's size from the table, the sign alternating every
     * 64 values (that is how the standard folds the filter). */
    for (int i = 0; i < 512; i++) {
        int32_t v = mp3_window_half[i <= 256 ? i : 512 - i];
        if ((i / 64) & 1)
            v = -v;
        synth_window[i] = v * (1 << (CBITS - 16));
    }
    /* The 32-point DCT-II of the synthesis is done by halving: the odd
     * outputs of each size N from N/2 differences. dct_cos[...] holds the
     * cosines of each size in turn (N = 32, 16, 8, 4, 2). */
    for (int n = 32, row = 0; n >= 2; n /= 2, row += n) {
        for (int m = 0; m < n / 2; m++)
            for (int k = 0; k < n / 2; k++)
                dct_cos[row + m][k] = q28(dcos(pi * (2 * m + 1) * (2 * k + 1) / (2.0 * n)));
    }
    for (int p = 0; p < 7; p++) {
        double t = dsin(p * pi / 12) / dcos(p * pi / 12);
        is_ratio[p][0] = q28(t / (1 + t));
        is_ratio[p][1] = q28(1 / (1 + t));
    }
    for (int s = 0; s < 2; s++) {
        double io = s ? 0.70710678118654752440 : 0.84089641525371454303;
        double v = 1.0;
        for (int k = 0; k < 32; k++) {
            is_lsf[s][k] = q28(v);
            v *= io;
        }
    }
    inv_sqrt2 = q28(0.70710678118654752440);
}

static inline int32_t clip(int64_t v)
{
    return v > LIMIT ? LIMIT : v < -LIMIT ? -LIMIT : (int32_t)v;
}

static inline int32_t mulc(int32_t a, int32_t c)
{
    return (int32_t)(((int64_t)a * c + (1 << (CBITS - 1))) >> CBITS);
}

/* ---------------------------------------------------------- bit reader -- */

struct mbits {
    const uint8_t *buf;
    size_t bytes;                   /* readable bytes (beyond: zeros)        */
    size_t pos;                     /* in bits                               */
};

static inline uint32_t mb_peek(const struct mbits *b, int n)
{
    size_t byte = b->pos >> 3;
    uint32_t w;
    if (byte + 4 <= b->bytes) {
        w = be32(b->buf + byte);
    } else {
        w = 0;
        for (int i = 0; i < 4; i++)
            w = w << 8 | (byte + (size_t)i < b->bytes ? b->buf[byte + (size_t)i] : 0);
    }
    return (w << (b->pos & 7)) >> (32 - n);
}

static inline uint32_t mb_get(struct mbits *b, int n)
{
    if (n == 0)
        return 0;
    uint32_t v = mb_peek(b, n);
    b->pos += (size_t)n;
    return v;
}

static int huff_value(struct mbits *b, const struct huff_lut *t)
{
    uint32_t off = 0;
    int bits = t->bits;
    for (int depth = 0; depth < 4; depth++) {
        uint32_t e = t->e[off + mb_peek(b, bits)];
        if (e & LEAF) {
            b->pos += (e >> 16) & 31;
            return (int)(e & 0xFFFF);
        }
        b->pos += (size_t)bits;
        if (e == 0)
            return 0;
        bits = (int)(e >> 16) & 31;
        off = e & 0xFFFF;
    }
    return 0;
}

/* -------------------------------------------------------------- frames -- */

struct header {
    int      lsf;                   /* 0: MPEG-1; 1: MPEG-2 or 2.5           */
    int      version;               /* 3 MPEG-1, 2 MPEG-2, 0 MPEG-2.5        */
    int      rate_index;            /* 0..8 for the sfb tables               */
    uint32_t rate, bitrate;         /* Hz, bits per second                   */
    uint32_t size;                  /* bytes in the frame                    */
    int      channels, mode, mode_ext;
    bool     crc;
    int      side_bytes;
};

static bool parse_header(const uint8_t *h, struct header *f)
{
    if (h[0] != 0xFF || (h[1] & 0xE0) != 0xE0)
        return false;
    int version = (h[1] >> 3) & 3, layer = (h[1] >> 1) & 3;
    int br = h[2] >> 4, sr = (h[2] >> 2) & 3;
    if (version == 1 || layer != 1 || br == 0 || br == 15 || sr == 3)
        return false;
    static const uint16_t kbps[2][15] = {
        { 0, 32, 40, 48, 56, 64, 80, 96, 112, 128, 160, 192, 224, 256, 320 },
        { 0, 8, 16, 24, 32, 40, 48, 56, 64, 80, 96, 112, 128, 144, 160 },
    };
    static const uint32_t rates[3] = { 44100, 48000, 32000 };
    f->version = version;
    f->lsf = version != 3;
    f->rate = rates[sr] >> (version == 3 ? 0 : version == 2 ? 1 : 2);
    f->rate_index = (version == 3 ? 0 : version == 2 ? 3 : 6) + sr;
    f->bitrate = kbps[f->lsf][br] * 1000u;
    f->size = (f->lsf ? 72 : 144) * f->bitrate / f->rate + ((h[2] >> 1) & 1);
    f->mode = h[3] >> 6;
    f->mode_ext = (h[3] >> 4) & 3;
    f->channels = f->mode == 3 ? 1 : 2;
    f->crc = !(h[1] & 1);
    f->side_bytes = f->lsf ? (f->channels == 1 ? 9 : 17) : (f->channels == 1 ? 17 : 32);
    return f->size >= 4u + (f->crc ? 2 : 0) + (unsigned)f->side_bytes;
}

struct gr_info {
    uint32_t part23, big_values, global_gain, sf_compress;
    bool     switching, mixed, preflag;
    uint8_t  block_type, sf_scale, count1_table;
    uint8_t  table[3], subblock_gain[3];
    uint32_t region1, region2;      /* line where regions 1 and 2 start     */
};

struct side_info {
    uint32_t main_data_begin;
    uint8_t  scfsi[2][4];
    struct gr_info gr[2][2];
};

struct decoder {
    struct mreader *r;
    struct header first;            /* the stream's first frame             */
    int      channels;              /* what we output                        */
    uint64_t audio_start, audio_end;    /* file range of the frames          */
    uint64_t xing_frames, xing_bytes;
    uint8_t  toc[100];
    bool     has_toc;
    bool     vbr;                   /* a Xing (not Info) or VBRI header      */
    uint32_t delay, padding;        /* LAME's encoder delay and padding      */
    uint64_t total;                 /* output samples (after trimming), 0: ? */
    uint64_t skip;                  /* samples still to drop                 */
    uint64_t produced;              /* samples handed out (counts toward total) */
    uint32_t preroll;               /* frames to decode silently (after seek) */
    /* The seek index: offsets (from audio_start) of frames 0, 16, 32... */
    uint32_t *index;
    uint32_t index_count, index_cap;
    uint64_t cur;                   /* the number of the next frame          */
    bool     exact;                 /* cur is known (not after an estimate)  */
    /* The bit reservoir: main data of the last frames, then this one. */
    uint8_t  res[RES_CAP + RES_PAD];
    size_t   res_len;
    /* Per channel state. */
    uint8_t  sf_long[2][22];
    uint8_t  sf_short[2][13][3];
    uint8_t  is_max_long[22];       /* MPEG-2 intensity: "not used" values  */
    uint8_t  is_max_short[13][3];
    int      intensity_scale;
    int32_t  is[576];
    int32_t  xr[2][576];
    uint32_t nonzero[2];            /* lines up to the last non-zero one     */
    int32_t  overlap[2][32][18];
    int32_t  vbuf[2][1024];
    uint32_t voff[2];
    /* Output of the last frame. */
    int32_t  pcm[1152 * 2];
    uint32_t pcm_frames, pcm_used;
};

/* --------------------------------------------------------- side info -- */

static void set_regions(const struct header *h, struct gr_info *g, uint32_t r0, uint32_t r1)
{
    const uint16_t *lng = mp3_sfb_long[h->rate_index], *sht = mp3_sfb_short[h->rate_index];
    if (g->switching && g->block_type == 2) {
        /* Region 0 is the first 9 short "windows" (3 bands x 3). */
        g->region1 = g->mixed ? lng[8] < 36 ? 36 : lng[8] : sht[3] * 3u;
        g->region2 = 576;
    } else if (g->switching) {
        g->region1 = lng[8];
        g->region2 = 576;
    } else {
        uint32_t a = r0 + 1, b = r0 + r1 + 2;
        g->region1 = lng[a > 22 ? 22 : a];
        g->region2 = lng[b > 22 ? 22 : b];
    }
    uint32_t end = g->big_values * 2;
    if (g->region1 > end)
        g->region1 = end;
    if (g->region2 > end)
        g->region2 = end;
}

static bool read_side_info(const struct header *h, const uint8_t *p, struct side_info *si)
{
    struct mbits b = { p, (size_t)h->side_bytes, 0 };
    int nch = h->channels, ngr = h->lsf ? 1 : 2;
    si->main_data_begin = mb_get(&b, h->lsf ? 8 : 9);
    mb_get(&b, h->lsf ? (nch == 1 ? 1 : 2) : (nch == 1 ? 5 : 3));
    memset(si->scfsi, 0, sizeof si->scfsi);
    if (!h->lsf)
        for (int ch = 0; ch < nch; ch++)
            for (int i = 0; i < 4; i++)
                si->scfsi[ch][i] = (uint8_t)mb_get(&b, 1);
    for (int gr = 0; gr < ngr; gr++) {
        for (int ch = 0; ch < nch; ch++) {
            struct gr_info *g = &si->gr[gr][ch];
            memset(g, 0, sizeof *g);
            g->part23 = mb_get(&b, 12);
            g->big_values = mb_get(&b, 9);
            if (g->big_values > 288)
                return false;
            g->global_gain = mb_get(&b, 8);
            g->sf_compress = mb_get(&b, h->lsf ? 9 : 4);
            g->switching = mb_get(&b, 1);
            uint32_t r0 = 0, r1 = 0;
            if (g->switching) {
                g->block_type = (uint8_t)mb_get(&b, 2);
                g->mixed = mb_get(&b, 1);
                if (g->block_type == 0)
                    return false;               /* forbidden */
                for (int i = 0; i < 2; i++)
                    g->table[i] = (uint8_t)mb_get(&b, 5);
                for (int i = 0; i < 3; i++)
                    g->subblock_gain[i] = (uint8_t)mb_get(&b, 3);
            } else {
                for (int i = 0; i < 3; i++)
                    g->table[i] = (uint8_t)mb_get(&b, 5);
                r0 = mb_get(&b, 4);
                r1 = mb_get(&b, 3);
            }
            if (!h->lsf)
                g->preflag = mb_get(&b, 1);
            g->sf_scale = (uint8_t)mb_get(&b, 1);
            g->count1_table = (uint8_t)mb_get(&b, 1);
            set_regions(h, g, r0, r1);
        }
    }
    return true;
}

/* ------------------------------------------------------ scale factors -- */

static const uint8_t slen_table[2][16] = {
    { 0, 0, 0, 0, 3, 1, 1, 1, 2, 2, 2, 3, 3, 3, 4, 4 },
    { 0, 1, 2, 3, 0, 1, 2, 3, 1, 2, 3, 1, 2, 3, 2, 3 },
};

static void read_scalefactors_mpeg1(struct decoder *d, struct mbits *b, const struct side_info *si,
                                    int gr, int ch)
{
    const struct gr_info *g = &si->gr[gr][ch];
    int s1 = slen_table[0][g->sf_compress], s2 = slen_table[1][g->sf_compress];
    if (g->switching && g->block_type == 2) {
        int sfb = 0;
        if (g->mixed) {
            for (; sfb < 8; sfb++)
                d->sf_long[ch][sfb] = (uint8_t)mb_get(b, s1);
            sfb = 3;
        }
        for (; sfb < 12; sfb++)
            for (int w = 0; w < 3; w++)
                d->sf_short[ch][sfb][w] = (uint8_t)mb_get(b, sfb < 6 ? s1 : s2);
        for (int w = 0; w < 3; w++)
            d->sf_short[ch][12][w] = 0;
        return;
    }
    static const uint8_t group_start[5] = { 0, 6, 11, 16, 21 };
    for (int grp = 0; grp < 4; grp++) {
        bool reuse = gr == 1 && si->scfsi[ch][grp] &&
                     !(si->gr[0][ch].switching && si->gr[0][ch].block_type == 2);
        if (reuse)
            continue;                   /* keep granule 0's values */
        for (int sfb = group_start[grp]; sfb < group_start[grp + 1]; sfb++)
            d->sf_long[ch][sfb] = (uint8_t)mb_get(b, grp < 2 ? s1 : s2);
    }
    d->sf_long[ch][21] = 0;
}

static const uint8_t lsf_counts[6][3][4] = {
    { { 6, 5, 5, 5 }, { 9, 9, 9, 9 }, { 6, 9, 9, 9 } },
    { { 6, 5, 7, 3 }, { 9, 9, 12, 6 }, { 6, 9, 12, 6 } },
    { { 11, 10, 0, 0 }, { 18, 18, 0, 0 }, { 15, 18, 0, 0 } },
    { { 7, 7, 7, 0 }, { 12, 12, 12, 0 }, { 6, 15, 12, 0 } },
    { { 6, 6, 6, 3 }, { 12, 9, 9, 6 }, { 6, 12, 9, 6 } },
    { { 8, 8, 5, 0 }, { 15, 12, 9, 0 }, { 6, 18, 9, 0 } },
};

static void read_scalefactors_lsf(struct decoder *d, struct mbits *b, struct gr_info *g,
                                  int ch, bool intensity_right)
{
    uint32_t sfc = g->sf_compress;
    int slen[4] = { 0, 0, 0, 0 }, table;
    if (!intensity_right) {
        if (sfc < 400) {
            slen[0] = (int)(sfc >> 4) / 5; slen[1] = (int)(sfc >> 4) % 5;
            slen[2] = (int)(sfc & 15) >> 2; slen[3] = (int)(sfc & 3);
            table = 0;
        } else if (sfc < 500) {
            sfc -= 400;
            slen[0] = (int)(sfc >> 2) / 5; slen[1] = (int)(sfc >> 2) % 5;
            slen[2] = (int)(sfc & 3);
            table = 1;
        } else {
            sfc -= 500;
            slen[0] = (int)sfc / 3; slen[1] = (int)sfc % 3;
            g->preflag = true;
            table = 2;
        }
    } else {
        d->intensity_scale = (int)(sfc & 1);
        sfc >>= 1;
        if (sfc < 180) {
            slen[0] = (int)sfc / 36; slen[1] = (int)(sfc % 36) / 6; slen[2] = (int)(sfc % 36) % 6;
            table = 3;
        } else if (sfc < 244) {
            sfc -= 180;
            slen[0] = (int)(sfc & 63) >> 4; slen[1] = (int)(sfc & 15) >> 2; slen[2] = (int)(sfc & 3);
            table = 4;
        } else {
            sfc -= 244;
            slen[0] = (int)sfc / 3; slen[1] = (int)sfc % 3;
            table = 5;
        }
    }
    int kind = g->switching && g->block_type == 2 ? (g->mixed ? 2 : 1) : 0;
    /* The scale factor "slots" in order: long bands, or (band, window)
     * pairs; a mixed block has six long bands, then short bands from 3. */
    int slot = 0;
    for (int part = 0; part < 4; part++) {
        int n = lsf_counts[table][kind][part];
        int max = (1 << slen[part]) - 1;
        for (int i = 0; i < n; i++, slot++) {
            int v = (int)mb_get(b, slen[part]);
            if (kind == 0) {
                if (slot < 21) {
                    d->sf_long[ch][slot] = (uint8_t)v;
                    d->is_max_long[slot] = (uint8_t)max;
                }
            } else if (kind == 2 && slot < 6) {
                d->sf_long[ch][slot] = (uint8_t)v;
                d->is_max_long[slot] = (uint8_t)max;
            } else {
                int k = kind == 2 ? slot - 6 + 9 : slot;     /* from band 3 */
                int sfb = k / 3, w = k % 3;
                if (sfb < 12) {
                    d->sf_short[ch][sfb][w] = (uint8_t)v;
                    d->is_max_short[sfb][w] = (uint8_t)max;
                }
            }
        }
    }
    d->sf_long[ch][21] = 0;
    d->is_max_long[21] = d->is_max_long[20];
    for (int w = 0; w < 3; w++) {
        d->sf_short[ch][12][w] = 0;
        d->is_max_short[12][w] = d->is_max_short[11][w];
    }
}

/* ------------------------------------------------------------ Huffman -- */

static const uint8_t linbits_of[32] = {
    0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
    1, 2, 3, 4, 6, 8, 10, 13, 4, 5, 6, 7, 8, 9, 11, 13,
};

static int32_t pair_value(struct mbits *b, int v, int linbits)
{
    if (linbits > 0 && v == 15)
        v += (int)mb_get(b, linbits);
    if (v != 0 && mb_get(b, 1))
        v = -v;
    return v;
}

/* Decode the spectrum into d->is[]; returns the number of lines up to the
 * last one that may be non-zero. */
static uint32_t read_huffman(struct decoder *d, struct mbits *b, const struct gr_info *g,
                             size_t end)
{
    int32_t *is = d->is;
    uint32_t line = 0, big_end = g->big_values * 2;
    for (int region = 0; region < 3; region++) {
        uint32_t stop = region == 0 ? g->region1 : region == 1 ? g->region2 : big_end;
        int t = g->table[region];
        const struct huff_lut *lut = &luts[t < 16 ? t : t < 24 ? 16 : 24];
        int size = t < 16 ? mp3_huff_sources[t].size : 16, linbits = linbits_of[t];
        if (lut->e == NULL) {                       /* table 0, 4, 14: zeros */
            for (; line < stop; line++)
                is[line] = 0;
            continue;
        }
        for (; line + 1 < stop + 1 && line < stop; line += 2) {
            if (b->pos > end) {
                is[line] = is[line + 1] = 0;
                continue;
            }
            int sym = huff_value(b, lut);
            is[line] = pair_value(b, sym / size, linbits);
            is[line + 1] = pair_value(b, sym % size, linbits);
        }
    }
    const struct huff_lut *quad = &luts[g->count1_table ? 33 : 32];
    while (line + 4 <= 576 && b->pos < end) {
        int sym = huff_value(b, quad);
        int32_t v[4] = { (sym >> 3) & 1, (sym >> 2) & 1, (sym >> 1) & 1, sym & 1 };
        for (int i = 0; i < 4; i++)
            if (v[i] && mb_get(b, 1))
                v[i] = -1;
        if (b->pos > end)
            break;                                  /* overran: drop it */
        for (int i = 0; i < 4; i++)
            is[line + (uint32_t)i] = v[i];
        line += 4;
    }
    uint32_t count = line;
    for (; line < 576; line++)
        is[line] = 0;
    while (count > 0 && is[count - 1] == 0)
        count--;
    return count;
}

/* ------------------------------------------------------- requantizing -- */

static const uint8_t pretab[22] = { 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 3, 3, 3, 2, 0 };

/* |v|^(4/3) * 2^(q / 4) in Q24, with v's sign, clipped. */
static inline int32_t requant(int32_t v, int q)
{
    if (v == 0)
        return 0;
    uint32_t a = (uint32_t)(v < 0 ? -v : v);
    if (a > 8206)
        a = 8206;
    int e = q >> 2;                                 /* floor */
    int s = 36 - pow43_exp[a] - e;
    uint64_t prod = (uint64_t)pow43_mant[a] * (uint32_t)root4[q & 3];
    int32_t r;
    if (s <= 0)
        r = LIMIT;
    else if (s >= 63)
        r = 0;
    else {
        uint64_t x = (prod + ((uint64_t)1 << (s - 1))) >> s;
        r = x > LIMIT ? LIMIT : (int32_t)x;
    }
    return v < 0 ? -r : r;
}

static void requantize(struct decoder *d, const struct header *h, const struct gr_info *g,
                       int ch, uint32_t count)
{
    int32_t *xr = d->xr[ch];
    const int32_t *is = d->is;
    const uint16_t *lng = mp3_sfb_long[h->rate_index], *sht = mp3_sfb_short[h->rate_index];
    int base = (int)g->global_gain - 210;
    int shift = g->sf_scale ? 4 : 2;
    memset(xr, 0, sizeof d->xr[ch]);
    if (g->switching && g->block_type == 2) {
        uint32_t line = 0;
        int sfb = 0;
        if (g->mixed) {
            for (int lb = 0; lb < 22 && lng[lb] < 36; lb++) {
                int q = base - shift * (d->sf_long[ch][lb] + (g->preflag ? pretab[lb] : 0));
                for (line = lng[lb]; line < lng[lb + 1] && line < 36; line++)
                    xr[line] = line < count ? requant(is[line], q) : 0;
            }
            line = 36;
            sfb = 3;
            while (sfb < 13 && sht[sfb] * 3u < 36)
                sfb++;
        }
        for (; sfb < 13 && line < count; sfb++) {
            uint32_t width = sht[sfb + 1] - sht[sfb];
            for (int w = 0; w < 3; w++) {
                int q = base - 8 * g->subblock_gain[w] - shift * d->sf_short[ch][sfb][w];
                for (uint32_t i = 0; i < width && line < 576; i++, line++)
                    xr[line] = line < count ? requant(is[line], q) : 0;
            }
        }
    } else {
        for (int sfb = 0; sfb < 22 && lng[sfb] < count; sfb++) {
            int q = base - shift * (d->sf_long[ch][sfb] + (g->preflag ? pretab[sfb] : 0));
            uint32_t stop = lng[sfb + 1] < count ? lng[sfb + 1] : count;
            for (uint32_t line = lng[sfb]; line < stop; line++)
                xr[line] = requant(is[line], q);
        }
    }
    d->nonzero[ch] = count;
}

/* -------------------------------------------------------------- stereo -- */

/* Apply intensity stereo to lines [from, to) of the right channel:
 * position `pos` of the band, or mid/side or nothing when it is "off". */
static void intensity_lines(struct decoder *d, const struct header *h, uint32_t from, uint32_t to,
                            int pos, int max, bool ms)
{
    int32_t *l = d->xr[0], *r = d->xr[1];
    bool off = h->lsf ? pos == max : pos >= 7;
    if (off) {
        if (ms)
            for (uint32_t i = from; i < to; i++) {
                int32_t m = l[i], s = r[i];
                l[i] = clip(mulc(m + s, inv_sqrt2));
                r[i] = clip(mulc(m - s, inv_sqrt2));
            }
        return;
    }
    if (!h->lsf) {
        int32_t kl = is_ratio[pos][0], kr = is_ratio[pos][1];
        for (uint32_t i = from; i < to; i++) {
            int32_t v = l[i];
            l[i] = mulc(v, kl);
            r[i] = mulc(v, kr);
        }
    } else {
        int32_t kl = 1 << CBITS, kr = 1 << CBITS;
        const int32_t *io = is_lsf[d->intensity_scale];
        if (pos & 1)
            kl = io[((pos + 1) >> 1) & 31];
        else
            kr = io[(pos >> 1) & 31];
        for (uint32_t i = from; i < to; i++) {
            int32_t v = l[i];
            l[i] = mulc(v, kl);
            r[i] = mulc(v, kr);
        }
    }
}

static void stereo(struct decoder *d, const struct header *h, const struct gr_info *g)
{
    bool ms = h->mode == 1 && (h->mode_ext & 2);
    bool intensity = h->mode == 1 && (h->mode_ext & 1);
    int32_t *l = d->xr[0], *r = d->xr[1];
    uint32_t span = d->nonzero[0] > d->nonzero[1] ? d->nonzero[0] : d->nonzero[1];
    if (!intensity) {
        if (ms)
            for (uint32_t i = 0; i < span; i++) {
                int32_t m = l[i], s = r[i];
                l[i] = clip(mulc(m + s, inv_sqrt2));
                r[i] = clip(mulc(m - s, inv_sqrt2));
            }
        d->nonzero[0] = d->nonzero[1] = span;
        return;
    }
    const uint16_t *lng = mp3_sfb_long[h->rate_index], *sht = mp3_sfb_short[h->rate_index];
    if (g->switching && g->block_type == 2) {
        /* Per window: intensity starts above the last non-zero band. */
        for (int w = 0; w < 3; w++) {
            int start = g->mixed ? 3 : 0, last = -1;
            for (int sfb = start; sfb < 13; sfb++) {
                uint32_t width = sht[sfb + 1] - sht[sfb];
                uint32_t at = sht[sfb] * 3 + (uint32_t)w * width;
                for (uint32_t i = 0; i < width; i++)
                    if (r[at + i] != 0)
                        last = sfb;
            }
            for (int sfb = start; sfb < 13; sfb++) {
                uint32_t width = sht[sfb + 1] - sht[sfb];
                uint32_t at = sht[sfb] * 3 + (uint32_t)w * width;
                int band = sfb < 12 ? sfb : 11;
                if (sfb <= last)
                    intensity_lines(d, h, at, at + width, 7, -1, ms);       /* "off" */
                else
                    intensity_lines(d, h, at, at + width, d->sf_short[1][band][w],
                                    d->is_max_short[band][w], ms);
            }
        }
        if (g->mixed)
            intensity_lines(d, h, 0, 36, 7, -1, ms);
    } else {
        int last = -1;
        for (int sfb = 0; sfb < 22; sfb++)
            for (uint32_t i = lng[sfb]; i < lng[sfb + 1]; i++)
                if (r[i] != 0)
                    last = sfb;
        for (int sfb = 0; sfb < 22; sfb++) {
            int band = sfb < 21 ? sfb : 20;
            if (sfb <= last)
                intensity_lines(d, h, lng[sfb], lng[sfb + 1], 7, -1, ms);
            else
                intensity_lines(d, h, lng[sfb], lng[sfb + 1], d->sf_long[1][band],
                                d->is_max_long[band], ms);
        }
    }
    d->nonzero[0] = d->nonzero[1] = 576;
}

/* ---------------------------------------------- reorder, alias, IMDCT -- */

static void reorder(struct decoder *d, const struct header *h, const struct gr_info *g, int ch)
{
    const uint16_t *sht = mp3_sfb_short[h->rate_index];
    int32_t tmp[576];
    int32_t *xr = d->xr[ch];
    int sfb = 0;
    uint32_t line = 0;
    if (g->mixed) {
        sfb = 3;
        while (sfb < 13 && sht[sfb] * 3u < 36)
            sfb++;
        line = sht[sfb] * 3u;
    }
    uint32_t first = line;
    for (; sfb < 13; sfb++) {
        uint32_t start = sht[sfb], width = sht[sfb + 1] - start;
        for (int w = 0; w < 3; w++)
            for (uint32_t i = 0; i < width; i++)
                tmp[(start + i) * 3 + (uint32_t)w] = xr[line++];
    }
    memcpy(xr + first, tmp + first, (576 - first) * sizeof(int32_t));
    d->nonzero[ch] = 576;
}

static void antialias(int32_t *xr, int subbands)
{
    for (int sb = 1; sb < subbands; sb++) {
        int32_t *a = xr + 18 * sb;
        for (int i = 0; i < 8; i++) {
            int32_t bu = a[-1 - i], bd = a[i];
            a[-1 - i] = clip(((int64_t)bu * alias_cs[i] - (int64_t)bd * alias_ca[i] +
                              (1 << (CBITS - 1))) >> CBITS);
            a[i] = clip(((int64_t)bd * alias_cs[i] + (int64_t)bu * alias_ca[i] +
                         (1 << (CBITS - 1))) >> CBITS);
        }
    }
}

/* 36-point IMDCT of one subband through an 18-point DCT-IV, windowed and
 * overlapped: out[0..17] are this granule's samples. */
static void imdct_long(const int32_t *in, int32_t *overlap, int32_t *out, const int32_t *win)
{
    int32_t c[18], y[36];
    for (int m = 0; m < 18; m++) {
        int64_t sum = 0;
        for (int k = 0; k < 18; k++)
            sum += (int64_t)in[k] * imdct_cos18[m][k];
        c[m] = clip((sum + (1 << (CBITS - 1))) >> CBITS);
    }
    for (int n = 0; n < 9; n++)
        y[n] = c[n + 9];
    for (int n = 9; n < 27; n++)
        y[n] = -c[26 - n];
    for (int n = 27; n < 36; n++)
        y[n] = -c[n - 27];
    for (int n = 0; n < 18; n++) {
        out[n] = clip((int64_t)mulc(y[n], win[n]) + overlap[n]);
        overlap[n] = mulc(y[n + 18], win[n + 18]);
    }
}

static void imdct_short(const int32_t *in, int32_t *overlap, int32_t *out)
{
    int32_t z[36];
    memset(z, 0, sizeof z);
    for (int w = 0; w < 3; w++) {
        int32_t c[6], y[12];
        for (int m = 0; m < 6; m++) {
            int64_t sum = 0;
            for (int k = 0; k < 6; k++)
                sum += (int64_t)in[k * 3 + w] * imdct_cos6[m][k];
            c[m] = clip((sum + (1 << (CBITS - 1))) >> CBITS);
        }
        for (int n = 0; n < 3; n++)
            y[n] = c[n + 3];
        for (int n = 3; n < 9; n++)
            y[n] = -c[8 - n];
        for (int n = 9; n < 12; n++)
            y[n] = -c[n - 9];
        for (int n = 0; n < 12; n++)
            z[6 + 6 * w + n] += mulc(y[n], win_short[n]);
    }
    for (int n = 0; n < 18; n++) {
        out[n] = clip((int64_t)z[n] + overlap[n]);
        overlap[n] = z[n + 18];
    }
}

/* ----------------------------------------------------------- synthesis -- */

/* DCT-II of size n (in place on x, n = 32..1): X[m] = sum x[k] cos(pi m (2k+1) / 2n).
 * Even outputs are the DCT of n/2 sums, odd ones come from the differences. */
static void dct2(int32_t *x, int n, int row)
{
    if (n == 1)
        return;
    int half = n / 2;
    int32_t sum[16], diff[16];
    for (int k = 0; k < half; k++) {
        sum[k] = clip((int64_t)x[k] + x[n - 1 - k]);
        diff[k] = clip((int64_t)x[k] - x[n - 1 - k]);
    }
    /* Odd outputs X[2m+1] = sum diff[k] cos(pi (2m+1)(2k+1) / 2n). */
    int32_t odd[16];
    for (int m = 0; m < half; m++) {
        int64_t acc = 0;
        for (int k = 0; k < half; k++)
            acc += (int64_t)diff[k] * dct_cos[row + m][k];
        odd[m] = clip((acc + (1 << (CBITS - 1))) >> CBITS);
    }
    dct2(sum, half, row + half);
    for (int m = 0; m < half; m++) {
        x[2 * m] = sum[m];
        x[2 * m + 1] = odd[m];
    }
}

/* 32 subband samples in, 32 output samples (Q23) out, every `stride`. */
static void synthesize(struct decoder *d, int ch, const int32_t *s, int32_t *out, int stride)
{
    int32_t x[32];
    memcpy(x, s, sizeof x);
    dct2(x, 32, 0);
    uint32_t off = d->voff[ch] = (d->voff[ch] - 64) & 1023;
    int32_t *v = d->vbuf[ch];
    /* V[i] = X'[16 + i] where X'[32] = 0, X'[64 - m] = -X'[m] and
     * X'[m + 64] = -X'[m] (the cosines turn over every 64). */
    for (int i = 0; i < 16; i++)
        v[(off + (uint32_t)i) & 1023] = x[16 + i];
    v[(off + 16) & 1023] = 0;
    for (int i = 17; i < 48; i++)
        v[(off + (uint32_t)i) & 1023] = -x[48 - i];
    for (int i = 48; i < 64; i++)
        v[(off + (uint32_t)i) & 1023] = -x[i - 48];
    for (int j = 0; j < 32; j++) {
        int64_t sum = 0;
        for (int i = 0; i < 8; i++) {
            sum += (int64_t)v[(off + 128 * (uint32_t)i + (uint32_t)j) & 1023] *
                   synth_window[64 * i + j];
            sum += (int64_t)v[(off + 128 * (uint32_t)i + 96 + (uint32_t)j) & 1023] *
                   synth_window[64 * i + 32 + j];
        }
        int64_t o = (sum + ((int64_t)1 << (FRAC + CBITS - 23 - 1))) >> (FRAC + CBITS - 23);
        if (o > 4 * SAMPLE_ONE)
            o = 4 * SAMPLE_ONE;
        if (o < -4 * SAMPLE_ONE)
            o = -4 * SAMPLE_ONE;
        out[j * stride] = (int32_t)o;
    }
}

/* Steps 5-8 for one channel of one granule: PCM into out (interleaved). */
static void granule_to_pcm(struct decoder *d, const struct gr_info *g, int ch,
                           const struct header *h, int32_t *out, int stride)
{
    int32_t *xr = d->xr[ch];
    bool shortb = g->switching && g->block_type == 2;
    if (shortb)
        reorder(d, h, g, ch);
    if (!shortb)
        antialias(xr, (int)((d->nonzero[ch] + 17) / 18 + 1 > 32 ? 32 : (d->nonzero[ch] + 17) / 18 + 1));
    else if (g->mixed)
        antialias(xr, 2);
    int32_t time[32][18];
    uint32_t live = (d->nonzero[ch] + 17) / 18;
    for (int sb = 0; sb < 32; sb++) {
        int32_t *ov = d->overlap[ch][sb];
        if ((uint32_t)sb >= live + 1 && !shortb) {
            /* Nothing here: the output is what overlaps from before. */
            for (int n = 0; n < 18; n++) {
                time[sb][n] = ov[n];
                ov[n] = 0;
            }
        } else if (shortb && !(g->mixed && sb < 2)) {
            imdct_short(xr + 18 * sb, ov, time[sb]);
        } else {
            int type = g->switching && !(g->mixed && sb < 2) ? g->block_type : 0;
            imdct_long(xr + 18 * sb, ov, time[sb], win_long[type]);
        }
        if (sb & 1)
            for (int n = 1; n < 18; n += 2)
                time[sb][n] = -time[sb][n];
    }
    for (int t = 0; t < 18; t++) {
        int32_t s[32];
        for (int sb = 0; sb < 32; sb++)
            s[sb] = time[sb][t];
        synthesize(d, ch, s, out + 32 * t * stride, stride);
    }
}

/* ------------------------------------------------------- one frame -- */

/* Decode the frame whose bytes are f[0..h->size): PCM into d->pcm. */
static void decode_frame(struct decoder *d, const struct header *h, const uint8_t *f)
{
    struct side_info si;
    int nch = h->channels, ngr = h->lsf ? 1 : 2;
    size_t side_at = 4 + (h->crc ? 2 : 0);
    bool ok = read_side_info(h, f + side_at, &si);
    /* Append this frame's main data to the reservoir. */
    size_t main_at = side_at + (size_t)h->side_bytes;
    size_t main_len = h->size - main_at;
    size_t before = d->res_len;
    if (before + main_len > RES_CAP) {
        size_t drop = before + main_len - RES_CAP;
        memmove(d->res, d->res + drop, before - drop);
        before -= drop;
    }
    memcpy(d->res + before, f + main_at, main_len);
    d->res_len = before + main_len;
    memset(d->res + d->res_len, 0, RES_PAD);
    if (ok && si.main_data_begin > before)
        ok = false;                     /* its data started before we came in */
    int spf = 576 * ngr;
    d->pcm_frames = (uint32_t)spf;
    d->pcm_used = 0;
    if (!ok) {
        memset(d->pcm, 0, sizeof d->pcm);
        return;
    }
    struct mbits b = { d->res, d->res_len, (before - si.main_data_begin) * 8 };
    int out_ch = d->channels;
    for (int gr = 0; gr < ngr; gr++) {
        for (int ch = 0; ch < nch; ch++) {
            struct gr_info *g = &si.gr[gr][ch];
            size_t start = b.pos, end = start + g->part23;
            if (h->lsf)
                read_scalefactors_lsf(d, &b, g, ch, ch == 1 && h->mode == 1 && (h->mode_ext & 1));
            else
                read_scalefactors_mpeg1(d, &b, &si, gr, ch);
            /* The last count1 quadruple may run past the end (it is then
             * dropped); scale factors that do mean a damaged granule. */
            uint32_t count = 0;
            if (b.pos <= end)
                count = read_huffman(d, &b, g, end);
            else
                memset(d->is, 0, sizeof d->is);
            b.pos = end;
            requantize(d, h, g, ch, count);
        }
        if (nch == 2)
            stereo(d, h, &si.gr[gr][0]);
        /* Two channels are always made side by side; a mono frame
         * straight into the output's layout. */
        int stride = nch == 2 ? 2 : out_ch;
        for (int ch = 0; ch < nch; ch++)
            granule_to_pcm(d, &si.gr[gr][ch], ch, h, d->pcm + 576 * gr * stride + ch, stride);
        if (nch == 1 && out_ch == 2)
            for (int i = 0; i < 576; i++)
                d->pcm[(576 * gr + i) * 2 + 1] = d->pcm[(576 * gr + i) * 2];
    }
    if (nch == 2 && out_ch == 1)        /* a stereo frame in a mono stream */
        for (int i = 0; i < spf; i++)
            d->pcm[i] = (int32_t)(((int64_t)d->pcm[2 * i] + d->pcm[2 * i + 1]) / 2);
}

/* Is there a frame of our stream at the reader's position? */
static bool frame_here(struct decoder *d, struct header *h, const uint8_t **bytes)
{
    size_t got;
    const uint8_t *p = mr_peek(d->r, 4, &got);
    if (got < 4 || !parse_header(p, h) || h->version != d->first.version ||
        h->rate != d->first.rate)
        return false;
    if (mr_tell(d->r) + h->size > d->audio_end)
        return false;
    p = mr_peek(d->r, h->size, &got);
    if (got < h->size)
        return false;
    *bytes = p;
    return true;
}

/* The next frame from the reader: 1 found (bytes in *bytes), 0 the end. */
static int next_frame(struct decoder *d, struct header *h, const uint8_t **bytes)
{
    for (uint32_t scanned = 0; scanned < 1u << 22; scanned++) {
        if (mr_tell(d->r) + 4 > d->audio_end)
            return 0;
        if (frame_here(d, h, bytes))
            return 1;
        if (mr_tell(d->r) + 4 > d->audio_end || mr_left(d->r) < 4)
            return 0;
        /* Slide to the next 0xFF. */
        size_t got;
        const uint8_t *p = mr_peek(d->r, 4096, &got);
        const uint8_t *ff = got > 1 ? memchr(p + 1, 0xFF, got - 1) : NULL;
        mr_skip(d->r, ff != NULL ? (uint64_t)(ff - p) : got);
    }
    return 0;
}

/* ---------------------------------------------------------- the stream -- */

/* Read a Xing/Info or VBRI header from the frame f (if it is one). */
static bool read_vbr_header(struct decoder *d, const struct header *h, const uint8_t *f)
{
    size_t at = 4 + (size_t)h->side_bytes + (h->crc ? 2 : 0);
    if (at + 8 <= h->size && (memcmp(f + at, "Xing", 4) == 0 || memcmp(f + at, "Info", 4) == 0)) {
        uint32_t flags = be32(f + at + 4);
        d->vbr = memcmp(f + at, "Xing", 4) == 0;
        size_t p = at + 8;
        if ((flags & 1) && p + 4 <= h->size) {
            d->xing_frames = be32(f + p);
            p += 4;
        }
        if ((flags & 2) && p + 4 <= h->size) {
            d->xing_bytes = be32(f + p);
            p += 4;
        }
        if ((flags & 4) && p + 100 <= h->size) {
            memcpy(d->toc, f + p, 100);
            d->has_toc = memcmp(f + at, "Xing", 4) == 0;   /* "Info": CBR */
            p += 100;
        }
        if (flags & 8)
            p += 4;
        /* The LAME tag: 9 bytes of version, then at +21 the delay and
         * padding, 12 bits each. */
        if (p + 24 <= h->size && (memcmp(f + p, "LAME", 4) == 0 || memcmp(f + p, "Lavc", 4) == 0 ||
                                   memcmp(f + p, "Lavf", 4) == 0)) {
            uint32_t v = be24(f + p + 21);
            d->delay = v >> 12;
            d->padding = v & 0xFFF;
        }
        return true;
    }
    at = 4 + 32;
    if (at + 18 <= h->size && memcmp(f + at, "VBRI", 4) == 0) {
        d->xing_bytes = be32(f + at + 10);
        d->xing_frames = be32(f + at + 14);
        d->vbr = true;
        return true;
    }
    return false;
}

static int mp3_open(struct decoder **out, struct mreader *r, struct stream_info *info)
{
    if (!tables_ready)
        make_tables();
    if (tables_failed)
        return -ENOMEM;
    struct decoder *d = calloc(1, sizeof *d);
    if (d == NULL)
        return -ENOMEM;
    d->r = r;
    uint64_t start = mr_tell(r);
    uint64_t tag = id3v2_size(r);
    d->audio_end = r->size;
    /* An ID3v1 tag ("TAG", 128 bytes) and an APEv2 tag at the end. */
    if (r->size >= 128) {
        uint8_t t[3];
        mr_seek(r, r->size - 128);
        if (mr_read(r, t, 3) == 3 && memcmp(t, "TAG", 3) == 0)
            d->audio_end -= 128;
    }
    if (d->audio_end >= 32) {
        uint8_t a[32];
        mr_seek(r, d->audio_end - 32);
        if (mr_read(r, a, 32) == 32 && memcmp(a, "APETAGEX", 8) == 0) {
            uint64_t size = le32(a + 12) + ((a[23] & 0x80) ? 32u : 0u);
            d->audio_end = size < d->audio_end ? d->audio_end - size : d->audio_end;
        }
    }
    mr_seek(r, start + tag);
    /* The first frame: one whose header is followed by another like it. */
    struct header h;
    const uint8_t *f = NULL;
    bool found = false;
    for (int tries = 0; tries < 64 && !found; tries++) {
        size_t got;
        const uint8_t *p;
        uint64_t limit = mr_tell(r) + 256 * 1024;
        for (;;) {
            p = mr_peek(r, 4, &got);
            if (got < 4 || mr_tell(r) > limit)
                break;
            if (parse_header(p, &h))
                break;
            mr_skip(r, 1);
        }
        if (got < 4 || mr_tell(r) > limit)
            break;
        uint64_t at = mr_tell(r);
        d->first = h;
        p = mr_peek(r, h.size + 4, &got);
        struct header h2;
        if (got >= h.size + 4 && parse_header(p + h.size, &h2) && h2.version == h.version &&
            h2.rate == h.rate)
            found = true;
        else if (got == h.size && at + h.size == d->audio_end)
            found = true;                   /* a file of one frame */
        else
            mr_seek(r, at + 1);
    }
    if (!found) {
        free(d);
        return DEC_ERR_FORMAT;
    }
    d->channels = h.channels;
    d->audio_start = mr_tell(r);
    size_t got;
    f = mr_peek(r, h.size, &got);
    if (got >= h.size && read_vbr_header(d, &h, f)) {
        mr_skip(r, h.size);                 /* not sound */
        d->audio_start = mr_tell(r);
    }
    int spf = h.lsf ? 576 : 1152;
    uint64_t frames = d->xing_frames;
    uint64_t bytes = d->audio_end > d->audio_start ? d->audio_end - d->audio_start : 0;
    if (frames == 0 && h.size > 0)
        frames = bytes / h.size;            /* constant bitrate: an estimate */
    uint64_t samples = frames * (uint64_t)spf;
    /* The filter banks delay the sound by 529 samples (528 + 1): drop
     * those always, and the encoder's own delay when we know it. */
    d->skip = d->delay + DECODER_DELAY;
    d->exact = true;
    if (d->delay + d->padding < samples && d->xing_frames > 0)
        d->total = samples - d->delay - d->padding;
    else
        d->total = d->xing_frames > 0 && samples > DECODER_DELAY ? samples - DECODER_DELAY : 0;
    /* The channel mode of a real frame (the Xing frame's says little). */
    struct header real = h;
    f = mr_peek(r, 4, &got);
    if (got >= 4 && parse_header(f, &real) && real.version == h.version)
        h.mode = real.mode;

    info->rate = h.rate;
    info->channels = (uint16_t)h.channels;
    info->bits = 0;
    info->frames = d->total > 0 ? d->total : samples > DECODER_DELAY ? samples - DECODER_DELAY : 0;
    info->vbr = d->vbr;
    uint64_t secs_x1000 = h.rate > 0 ? info->frames * 1000 / h.rate : 0;
    info->bitrate = secs_x1000 > 0 && d->xing_frames > 0
                    ? (uint32_t)((d->xing_bytes ? d->xing_bytes : bytes) * 8000 / secs_x1000)
                    : h.bitrate;
    static const char *const modes[4] = { "stereo", "joint stereo", "dual channel", "mono" };
    snprintf(info->detail, sizeof info->detail, "MPEG-%s Layer III, %s",
             h.version == 3 ? "1" : h.version == 2 ? "2" : "2.5", modes[h.mode]);
    *out = d;
    return 0;
}

/* The reader is at the start of frame d->cur: put it in the index. */
static void note_frame(struct decoder *d)
{
    if (d->exact && d->cur == (uint64_t)d->index_count * INDEX_STEP) {
        uint64_t off = mr_tell(d->r) - d->audio_start;
        if (d->index_count == d->index_cap && off <= UINT32_MAX) {
            uint32_t cap = d->index_cap ? d->index_cap * 2 : 256;
            uint32_t *grown = realloc(d->index, cap * sizeof *grown);
            if (grown != NULL) {
                d->index = grown;
                d->index_cap = cap;
            }
        }
        if (d->index_count < d->index_cap && off <= UINT32_MAX)
            d->index[d->index_count++] = (uint32_t)off;
    }
    d->cur++;
}

static long mp3_read(struct decoder *d, int32_t *out, size_t max_frames)
{
    for (;;) {
        if (d->total > 0 && d->produced >= d->total)
            return 0;
        if (d->pcm_used >= d->pcm_frames) {
            struct header h;
            const uint8_t *f;
            if (next_frame(d, &h, &f) <= 0)
                return d->r->error < 0 ? d->r->error : 0;
            note_frame(d);
            decode_frame(d, &h, f);
            mr_skip(d->r, h.size);
            if (d->preroll > 0) {
                d->preroll--;
                d->pcm_used = d->pcm_frames;
                continue;
            }
        }
        uint32_t avail = d->pcm_frames - d->pcm_used;
        if (d->skip > 0) {
            uint32_t n = d->skip < avail ? (uint32_t)d->skip : avail;
            d->pcm_used += n;
            d->skip -= n;
            continue;
        }
        size_t n = avail < max_frames ? avail : max_frames;
        if (d->total > 0 && n > d->total - d->produced)
            n = (size_t)(d->total - d->produced);
        memcpy(out, d->pcm + (size_t)d->pcm_used * (size_t)d->channels,
               n * (size_t)d->channels * sizeof(int32_t));
        d->pcm_used += (uint32_t)n;
        d->produced += n;
        return (long)n;
    }
}

/* Forget everything that carries over from frame to frame. */
static void reset_state(struct decoder *d)
{
    d->res_len = 0;
    memset(d->overlap, 0, sizeof d->overlap);
    memset(d->vbuf, 0, sizeof d->vbuf);
    d->voff[0] = d->voff[1] = 0;
    d->pcm_frames = d->pcm_used = 0;
}

/* Where frame `index` starts, estimated from the table of contents or
 * (constant bitrate) by proportion. */
static uint64_t estimate_offset(struct decoder *d, uint64_t index, uint64_t total_frames)
{
    uint64_t bytes = d->audio_end - d->audio_start;
    uint64_t offset;
    if (d->has_toc && total_frames > 0) {
        /* 100 points, each a fraction /256 of the file. */
        uint64_t permille = index * 1000 / total_frames;
        uint32_t pct = (uint32_t)(permille / 10);
        if (pct > 99)
            pct = 99;
        uint32_t a = d->toc[pct], b = pct < 99 ? d->toc[pct + 1] : 256;
        if (b < a)
            b = a;
        uint64_t frac = (uint64_t)a * 10 + (uint64_t)(b - a) * (permille % 10);
        offset = (d->xing_bytes ? d->xing_bytes : bytes) * frac / 2560;
    } else {
        offset = total_frames > 0 ? bytes * index / total_frames : 0;
    }
    return offset > bytes ? bytes : offset;
}

/* Put the reader at the start of frame `index` by the index and walking
 * frame headers. False when that would read too much. */
static bool walk_to(struct decoder *d, uint64_t index)
{
    uint64_t point = index / INDEX_STEP;
    if (point >= d->index_count)
        point = d->index_count > 0 ? d->index_count - 1 : 0;
    mr_seek(d->r, d->audio_start + (d->index_count > 0 ? d->index[point] : 0));
    uint64_t from = mr_tell(d->r);
    d->exact = true;
    d->cur = point * INDEX_STEP;
    while (d->cur < index) {
        if (mr_tell(d->r) - from > WALK_BUDGET)
            return false;
        struct header h;
        const uint8_t *f;
        if (next_frame(d, &h, &f) <= 0)
            return d->r->error == 0;        /* the end: seek there */
        note_frame(d);
        mr_skip(d->r, h.size);
    }
    return true;
}

static int64_t mp3_seek(struct decoder *d, uint64_t frame)
{
    int spf = d->first.lsf ? 576 : 1152;
    uint64_t total_frames = d->xing_frames;
    uint64_t bytes = d->audio_end - d->audio_start;
    if (total_frames == 0 && d->first.size > 0)
        total_frames = bytes / d->first.size;
    if (d->total > 0 && frame > d->total)
        frame = d->total;
    uint64_t want = frame + d->delay + DECODER_DELAY;      /* stream sample */
    uint64_t index = want / (uint64_t)spf;
    if (total_frames > 0 && index >= total_frames)
        index = total_frames;
    /* Start earlier: frame index - 1 must be decoded for its overlap, and
     * its main data may begin up to 511 bytes (MPEG-2: 255) back in the
     * frames before it - how many frames that is depends on their size:
     * this file's (constant bitrate) or the smallest there is (VBR). */
    const struct header *h = &d->first;
    uint32_t reach = h->lsf ? 255 : 511;
    uint32_t smallest = h->rate > 0 ? (h->lsf ? 72u * 8000 : 144u * 32000) / h->rate : 0;
    uint32_t size = d->vbr || h->size == 0 ? smallest : h->size;
    uint32_t overhead = 4 + (uint32_t)h->side_bytes + (h->crc ? 2 : 0);
    uint32_t payload = size > overhead + 8 ? size - overhead : 8;
    uint64_t back = 2 + (reach + payload - 1) / payload;
    if (back > 40)
        back = 40;
    uint64_t start_index = index >= back ? index - back : 0;
    reset_state(d);
    if (!walk_to(d, start_index)) {
        mr_seek(d->r, d->audio_start + estimate_offset(d, start_index, total_frames));
        d->exact = false;           /* we only guess which frame this is */
        d->cur = start_index;
    }
    reset_state(d);
    /* Decode the frames before `index` silently and drop the samples
     * before `want` in it. */
    d->preroll = (uint32_t)(index - start_index);
    uint64_t at = index * (uint64_t)spf;
    d->skip = want > at ? want - at : 0;
    d->produced = frame;
    return (int64_t)frame;
}

static void mp3_close(struct decoder *d)
{
    free(d->index);
    free(d);
}

const struct decoder_ops mp3_decoder = { mp3_open, mp3_read, mp3_seek, mp3_close };
