/*
 * flac.c - the FLAC decoder (Free Lossless Audio Codec), from scratch.
 *
 * A FLAC file is "fLaC", metadata blocks (STREAMINFO first: the rate,
 * channels, bits, total samples and an MD5 of the decoded audio; also
 * SEEKTABLE, VORBIS_COMMENT with the tags, PICTURE...), then FRAMES.
 *
 * A FRAME holds one block of samples (typically 4096) for every channel:
 *   header   a 14-bit sync code 11111111111110, the block size, rate,
 *            channel layout and sample size (each either coded in four
 *            bits or "see the end of the header" or "see STREAMINFO"),
 *            the frame or sample number (UTF-8 style), and a CRC-8
 *   subframes one per channel, each predicting its samples:
 *            CONSTANT  one value for the whole block
 *            VERBATIM  the samples as they are
 *            FIXED     a fixed polynomial of order 0-4 predicts each
 *                      sample from the ones before (order 2: 2a - b,
 *                      a straight line) and the RESIDUAL corrects it
 *            LPC       linear prediction with up to 32 coefficients
 *                      chosen by the encoder, and the residual
 *   footer   padding to a byte, CRC-16
 *
 * RESIDUALS are Rice codes: a number n = q * 2^k + r is written as q zero
 * bits, a one, then r in k bits - short for the small numbers prediction
 * leaves. Signed numbers are folded first (0, -1, 1, -2, 2 -> 0, 1, 2, 3,
 * 4). The block is cut into 2^order partitions, each with its own k.
 *
 * STEREO is often coded as left/side, side/right or mid/side (side =
 * left - right, one bit wider): we undo that after the subframes.
 *
 * ROBUSTNESS: a frame whose header doesn't check out (CRC-8), or whose
 * subframes don't make sense, is skipped: we look for the next sync code
 * and go on, so a damaged file plays with a skip instead of stopping. A
 * Rice code can't run longer than the bits that are there; a predictor
 * can't be longer than the block; all sums are 64-bit.
 */
#include "core.h"

#define FLAC_MAX_BLOCK      65535
#define FLAC_MAX_SEEKPOINTS 4096

struct bitreader {
    struct mreader *r;
    uint64_t cache;                 /* bits not yet used, at the top         */
    int      count;                 /* how many                              */
    bool     eof;                   /* we ran out of file (bits read as 0)   */
};

struct seekpoint {
    uint64_t sample, offset;
};

struct decoder {
    struct mreader *r;
    struct bitreader br;
    uint32_t rate;
    uint16_t channels, bits;
    uint32_t min_block, max_block;
    uint64_t total;                 /* samples per channel (0 = unknown)     */
    uint8_t  md5[16];
    uint64_t first_frame;           /* file offset of the first frame        */
    struct seekpoint *seek;
    size_t   seek_count;
    /* The decoded frame, and how much of it was handed out. */
    int32_t *block[DEC_MAX_CHANNELS];
    uint32_t block_size, block_used;
    uint64_t block_sample;          /* sample number of block[..][0]         */
    uint64_t skip;                  /* samples to drop (after a seek)        */
    uint32_t frame_bits;            /* bits per sample of the current frame  */
    uint64_t decoded;               /* the sample number of the next one     */
};

/* ---------------------------------------------------------- bit reader -- */

static void br_init(struct bitreader *b, struct mreader *r)
{
    b->r = r;
    b->cache = 0;
    b->count = 0;
    b->eof = false;
}

/* Fill the cache with whole bytes, as far as the file goes. */
static void br_refill(struct bitreader *b)
{
    while (b->count <= 56) {
        int c = mr_byte(b->r);
        if (c < 0)
            return;
        b->cache |= (uint64_t)c << (56 - b->count);
        b->count += 8;
    }
}

/* n bits (0..32) as an unsigned number. Past the end of the file they
 * read as zeros, and `eof` says the frame is broken. */
static uint32_t br_get(struct bitreader *b, int n)
{
    if (n == 0)
        return 0;
    if (b->count < n)
        br_refill(b);
    if (b->count < n) {
        b->eof = true;
        b->cache = 0;
        b->count = 0;
        return 0;
    }
    uint32_t v = (uint32_t)(b->cache >> (64 - n));
    b->cache <<= n;
    b->count -= n;
    return v;
}

static int32_t br_get_signed(struct bitreader *b, int n)
{
    if (n == 0)
        return 0;
    uint32_t v = br_get(b, n);
    if (n < 32 && (v & (1u << (n - 1))))
        v |= ~0u << n;
    return (int32_t)v;
}

/* Count zero bits up to a one (and use the one). Gives up at `limit`. */
/* Count zero bits up to a one (and use the one). Gives up at `limit`. */
static uint32_t br_unary(struct bitreader *b, uint32_t limit)
{
    uint32_t zeros = 0;
    for (;;) {
        if (b->count == 0) {
            br_refill(b);
            if (b->count == 0) {
                b->eof = true;
                return limit + 1;
            }
        }
        if (b->cache != 0) {
            int lead = __builtin_clzll(b->cache);
            if (lead < b->count) {
                zeros += (uint32_t)lead;
                b->cache <<= lead + 1;
                b->count -= lead + 1;
                return zeros;
            }
        }
        zeros += (uint32_t)b->count;
        b->cache = 0;
        b->count = 0;
        if (zeros > limit)
            return limit + 1;
    }
}

/* Drop the bits to the next byte boundary; then reading is by bytes again
 * and the reader's position is where the bit reader is. */
static void br_align(struct bitreader *b)
{
    int drop = b->count % 8;
    b->cache <<= drop;
    b->count -= drop;
}

/* Hand bytes that were read ahead back to the file reader. */
static void br_release(struct bitreader *b)
{
    br_align(b);
    if (b->count > 0) {
        uint64_t pos = mr_tell(b->r);
        mr_seek(b->r, pos - (uint64_t)(b->count / 8));
    }
    b->cache = 0;
    b->count = 0;
}

/* ------------------------------------------------------------ headers -- */

static const uint8_t crc8_table_seed = 0x07;

static uint8_t crc8(const uint8_t *p, size_t n)
{
    uint8_t crc = 0;
    while (n--) {
        crc ^= *p++;
        for (int i = 0; i < 8; i++)
            crc = (uint8_t)(crc & 0x80 ? (crc << 1) ^ crc8_table_seed : crc << 1);
    }
    return crc;
}

struct frame_header {
    uint32_t block_size;
    uint32_t rate;
    uint32_t channels;
    uint32_t assignment;            /* 0-7 independent, 8 L/S, 9 S/R, 10 M/S */
    uint32_t bits;
    uint64_t number;                /* frame or sample number               */
    bool     variable;              /* number is a sample number            */
};

/*
 * Parse a frame header at h[0..n) (n >= 16 when there are that many).
 * Returns its length, or 0 if it isn't a valid one.
 */
static size_t parse_header(const struct decoder *d, const uint8_t *h, size_t n,
                           struct frame_header *f)
{
    if (n < 6 || h[0] != 0xFF || (h[1] & 0xFE) != 0xF8)
        return 0;
    f->variable = h[1] & 1;
    uint32_t bs_code = h[2] >> 4, rate_code = h[2] & 15;
    uint32_t ch_code = h[3] >> 4, bits_code = (h[3] >> 1) & 7;
    if (bs_code == 0 || rate_code == 15 || ch_code > 10 || bits_code == 3 || (h[3] & 1))
        return 0;
    /* The UTF-8 style number: up to 7 bytes, 36 bits. */
    size_t at = 4;
    uint32_t first = h[at++];
    int extra = 0;
    uint64_t number;
    if (!(first & 0x80)) {
        number = first;
    } else if ((first & 0xE0) == 0xC0) {
        number = first & 0x1F; extra = 1;
    } else if ((first & 0xF0) == 0xE0) {
        number = first & 0x0F; extra = 2;
    } else if ((first & 0xF8) == 0xF0) {
        number = first & 0x07; extra = 3;
    } else if ((first & 0xFC) == 0xF8) {
        number = first & 0x03; extra = 4;
    } else if ((first & 0xFE) == 0xFC) {
        number = first & 0x01; extra = 5;
    } else if (first == 0xFE) {
        number = 0; extra = 6;
    } else {
        return 0;
    }
    if (at + (size_t)extra + 3 > n)
        return 0;
    for (int i = 0; i < extra; i++) {
        uint32_t c = h[at++];
        if ((c & 0xC0) != 0x80)
            return 0;
        number = number << 6 | (c & 0x3F);
    }
    f->number = number;
    if (bs_code == 1)
        f->block_size = 192;
    else if (bs_code <= 5)
        f->block_size = 576u << (bs_code - 2);
    else if (bs_code == 6)
        f->block_size = h[at++] + 1u;
    else if (bs_code == 7) {
        f->block_size = be16(h + at) + 1u;
        at += 2;
    } else
        f->block_size = 256u << (bs_code - 8);
    static const uint32_t rates[12] = { 0, 88200, 176400, 192000, 8000, 16000, 22050,
                                        24000, 32000, 44100, 48000, 96000 };
    if (rate_code == 0)
        f->rate = d->rate;
    else if (rate_code < 12)
        f->rate = rates[rate_code];
    else if (rate_code == 12)
        f->rate = h[at++] * 1000u;
    else if (rate_code == 13) {
        f->rate = be16(h + at);
        at += 2;
    } else {
        f->rate = be16(h + at) * 10u;
        at += 2;
    }
    static const uint8_t bit_sizes[8] = { 0, 8, 12, 0, 16, 20, 24, 32 };
    f->bits = bits_code == 0 ? d->bits : bit_sizes[bits_code];
    f->assignment = ch_code;
    f->channels = ch_code < 8 ? ch_code + 1 : 2;
    if (at >= n || crc8(h, at) != h[at])
        return 0;
    if (f->block_size > FLAC_MAX_BLOCK || f->bits < 4 || f->bits > 32 ||
        f->channels != d->channels || (d->max_block && f->block_size > d->max_block))
        return 0;
    return at + 1;
}

/* --------------------------------------------------------- subframes -- */

static bool read_residual(struct decoder *d, int32_t *out, uint32_t block, uint32_t order)
{
    struct bitreader *b = &d->br;
    uint32_t method = br_get(b, 2);
    if (method > 1)
        return false;
    int param_bits = method == 0 ? 4 : 5;
    uint32_t escape = method == 0 ? 15 : 31;
    uint32_t partition_order = br_get(b, 4);
    uint32_t partitions = 1u << partition_order;
    if ((block >> partition_order) << partition_order != block ||
        (block >> partition_order) < order)
        return false;
    uint32_t i = order;
    for (uint32_t p = 0; p < partitions; p++) {
        uint32_t count = (block >> partition_order) - (p == 0 ? order : 0);
        uint32_t k = br_get(b, param_bits);
        if (k == escape) {
            uint32_t raw = br_get(b, 5);
            for (uint32_t j = 0; j < count; j++)
                out[i++] = br_get_signed(b, (int)raw);
        } else {
            for (uint32_t j = 0; j < count; j++) {
                uint32_t q = br_unary(b, 1u << 20);
                if (q > (1u << 20) || (k > 0 && q >= (1u << (32 - k))))
                    return false;
                uint32_t v = q << k | br_get(b, (int)k);
                out[i++] = (int32_t)(v >> 1) ^ -(int32_t)(v & 1);
            }
        }
        if (b->eof)
            return false;
    }
    return true;
}

/* Undo a prediction: out[i] += prediction from the `order` before. */
static void restore_fixed(int32_t *s, uint32_t block, uint32_t order)
{
    for (uint32_t i = order; i < block; i++) {
        int64_t p;
        switch (order) {
        case 0:  p = 0; break;
        case 1:  p = s[i - 1]; break;
        case 2:  p = 2 * (int64_t)s[i - 1] - s[i - 2]; break;
        case 3:  p = 3 * (int64_t)s[i - 1] - 3 * (int64_t)s[i - 2] + s[i - 3]; break;
        default: p = 4 * (int64_t)s[i - 1] - 6 * (int64_t)s[i - 2] + 4 * (int64_t)s[i - 3] -
                     s[i - 4]; break;
        }
        s[i] = (int32_t)(uint32_t)(p + s[i]);
    }
}

static void restore_lpc(int32_t *s, uint32_t block, const int32_t *coef, uint32_t order,
                        int shift)
{
    for (uint32_t i = order; i < block; i++) {
        int64_t sum = 0;
        for (uint32_t j = 0; j < order; j++)
            sum += (int64_t)coef[j] * s[i - 1 - j];
        s[i] = (int32_t)(uint32_t)((sum >> shift) + s[i]);
    }
}

static bool read_subframe(struct decoder *d, int32_t *out, uint32_t block, uint32_t bits)
{
    struct bitreader *b = &d->br;
    if (br_get(b, 1) != 0)
        return false;
    uint32_t type = br_get(b, 6);
    uint32_t wasted = 0;
    if (br_get(b, 1)) {
        wasted = br_unary(b, 32) + 1;
        if (wasted >= bits)
            return false;
        bits -= wasted;
    }
    if (bits > 32)
        return false;           /* a 33-bit side channel: not supported */
    if (type == 0) {
        int32_t v = br_get_signed(b, (int)bits);
        for (uint32_t i = 0; i < block; i++)
            out[i] = v;
    } else if (type == 1) {
        for (uint32_t i = 0; i < block; i++)
            out[i] = br_get_signed(b, (int)bits);
    } else if (type >= 8 && type <= 12) {
        uint32_t order = type - 8;
        if (order > block)
            return false;
        for (uint32_t i = 0; i < order; i++)
            out[i] = br_get_signed(b, (int)bits);
        if (!read_residual(d, out, block, order))
            return false;
        restore_fixed(out, block, order);
    } else if (type >= 32) {
        uint32_t order = type - 31;
        if (order > block)
            return false;
        for (uint32_t i = 0; i < order; i++)
            out[i] = br_get_signed(b, (int)bits);
        uint32_t precision = br_get(b, 4) + 1;
        if (precision == 16)
            return false;
        int shift = br_get_signed(b, 5);
        if (shift < 0)
            return false;
        int32_t coef[32];
        for (uint32_t i = 0; i < order; i++)
            coef[i] = br_get_signed(b, (int)precision);
        if (!read_residual(d, out, block, order))
            return false;
        restore_lpc(out, block, coef, order, shift);
    } else {
        return false;
    }
    if (wasted > 0)
        for (uint32_t i = 0; i < block; i++)
            out[i] = (int32_t)((uint32_t)out[i] << wasted);
    return !b->eof;
}

/* ------------------------------------------------------------- frames -- */

/* Find the next frame header from the reader's position and decode the
 * frame. 1: decoded; 0: end of file; < 0: an error. */
static int decode_frame(struct decoder *d)
{
    struct mreader *r = d->r;
    for (int attempts = 0; attempts < 1 << 20; attempts++) {
        size_t got;
        const uint8_t *h = mr_peek(r, 16, &got);
        if (got < 6)
            return r->error < 0 ? r->error : 0;
        if (h[0] != 0xFF || (h[1] & 0xFE) != 0xF8) {
            /* Not a sync code: slide to the next 0xFF. */
            const uint8_t *p = mr_peek(r, 4096, &got);
            const uint8_t *ff = memchr(p + 1, 0xFF, got - 1);
            mr_skip(r, ff != NULL ? (uint64_t)(ff - p) : got);
            continue;
        }
        struct frame_header f;
        size_t header = parse_header(d, h, got, &f);
        if (header == 0) {
            mr_skip(r, 1);
            continue;
        }
        uint64_t frame_start = mr_tell(r);
        mr_skip(r, header);
        br_init(&d->br, r);
        bool ok = true;
        uint32_t block = f.block_size;
        for (uint32_t c = 0; c < f.channels && ok; c++) {
            uint32_t bits = f.bits;
            /* The side channel has one bit more. */
            if ((f.assignment == 8 && c == 1) || (f.assignment == 9 && c == 0) ||
                (f.assignment == 10 && c == 1))
                bits++;
            ok = read_subframe(d, d->block[c], block, bits);
        }
        br_align(&d->br);
        br_get(&d->br, 16);             /* CRC-16 (not checked: see above) */
        br_release(&d->br);
        if (!ok) {
            /* A damaged frame: look for the next one after its header. */
            mr_seek(r, frame_start + 1);
            continue;
        }
        int32_t *a = d->block[0], *bb = d->block[1];
        switch (f.assignment) {
        case 8:                         /* left, side: right = left - side */
            for (uint32_t i = 0; i < block; i++)
                bb[i] = (int32_t)((uint32_t)a[i] - (uint32_t)bb[i]);
            break;
        case 9:                         /* side, right: left = side + right */
            for (uint32_t i = 0; i < block; i++)
                a[i] = (int32_t)((uint32_t)a[i] + (uint32_t)bb[i]);
            break;
        case 10:                        /* mid, side */
            for (uint32_t i = 0; i < block; i++) {
                int64_t side = bb[i];
                int64_t mid = (int64_t)a[i] * 2 | (side & 1);
                a[i] = (int32_t)((mid + side) >> 1);
                bb[i] = (int32_t)((mid - side) >> 1);
            }
            break;
        }
        d->block_size = block;
        d->block_used = 0;
        d->frame_bits = f.bits;
        /* A fixed-size stream numbers its frames: all have the size of
         * the first (STREAMINFO's maximum) except the last. */
        d->block_sample = f.variable ? f.number
                                     : f.number * (d->max_block ? d->max_block : block);
        d->decoded = d->block_sample + block;
        return 1;
    }
    return DEC_ERR_FORMAT;
}

/* ---------------------------------------------------------- metadata -- */

static int flac_open(struct decoder **out, struct mreader *r, struct stream_info *info)
{
    uint64_t tag = id3v2_size(r);
    if (tag > 0)
        mr_skip(r, tag);
    uint8_t magic[4];
    if (mr_read(r, magic, 4) != 4 || memcmp(magic, "fLaC", 4) != 0)
        return DEC_ERR_FORMAT;
    struct decoder *d = calloc(1, sizeof *d);
    if (d == NULL)
        return -ENOMEM;
    d->r = r;
    bool have_info = false, last = false;
    int err = 0;
    for (int blocks = 0; !last && blocks < 1000; blocks++) {
        uint8_t h[4];
        if (mr_read(r, h, 4) != 4) {
            err = DEC_ERR_FORMAT;
            break;
        }
        last = h[0] & 0x80;
        uint32_t type = h[0] & 0x7F, size = be24(h + 1);
        uint64_t next = mr_tell(r) + size;
        if (type == 0) {
            uint8_t s[34];
            if (size < 34 || mr_read(r, s, 34) != 34) {
                err = DEC_ERR_FORMAT;
                break;
            }
            d->min_block = be16(s);
            d->max_block = be16(s + 2);
            d->rate = be24(s + 10) >> 4;
            d->channels = (uint16_t)(((s[12] >> 1) & 7) + 1);
            d->bits = (uint16_t)((((s[12] & 1) << 4) | (s[13] >> 4)) + 1);
            d->total = (uint64_t)(s[13] & 15) << 32 | be32(s + 14);
            memcpy(d->md5, s + 18, 16);
            have_info = true;
        } else if (type == 3 && d->seek == NULL && size / 18 > 0) {
            size_t count = size / 18 < FLAC_MAX_SEEKPOINTS ? size / 18 : FLAC_MAX_SEEKPOINTS;
            d->seek = calloc(count, sizeof *d->seek);
            for (size_t i = 0; d->seek != NULL && i < count; i++) {
                uint8_t p[18];
                if (mr_read(r, p, 18) != 18)
                    break;
                uint64_t sample = (uint64_t)be32(p) << 32 | be32(p + 4);
                if (sample == UINT64_MAX)
                    continue;               /* a placeholder */
                d->seek[d->seek_count].sample = sample;
                d->seek[d->seek_count].offset = (uint64_t)be32(p + 8) << 32 | be32(p + 12);
                d->seek_count++;
            }
        }
        if (!mr_seek(r, next)) {
            err = DEC_ERR_FORMAT;
            break;
        }
    }
    if (err == 0 && !have_info)
        err = DEC_ERR_FORMAT;
    if (err == 0 && (d->rate < 4000 || d->rate > 192000 || d->bits < 4 || d->bits > 32 ||
                     d->max_block > FLAC_MAX_BLOCK || (d->max_block && d->max_block < 16)))
        err = DEC_ERR_UNSUPPORTED;
    if (err == 0) {
        uint32_t biggest = d->max_block ? d->max_block : FLAC_MAX_BLOCK;
        for (unsigned c = 0; c < d->channels && err == 0; c++)
            if ((d->block[c] = malloc(biggest * sizeof(int32_t))) == NULL)
                err = -ENOMEM;
    }
    if (err < 0) {
        for (unsigned c = 0; c < DEC_MAX_CHANNELS; c++)
            free(d->block[c]);
        free(d->seek);
        free(d);
        return err;
    }
    d->first_frame = mr_tell(r);
    info->rate = d->rate;
    info->channels = d->channels;
    info->bits = d->bits;
    info->frames = d->total;
    uint64_t audio_bytes = r->size > d->first_frame ? r->size - d->first_frame : 0;
    info->bitrate = d->total > 0 ? (uint32_t)(audio_bytes * 8 * d->rate / d->total) : 0;
    info->vbr = true;
    snprintf(info->detail, sizeof info->detail, "FLAC, %u-bit", d->bits);
    *out = d;
    return 0;
}

/* Fit a frame's samples to the stream's output scale (full scale 2^23). */
static int32_t scale_sample(int32_t v, uint32_t bits)
{
    if (bits <= 24)
        return (int32_t)((uint32_t)v << (24 - bits));
    return v >> (bits - 24);
}

static long flac_read(struct decoder *d, int32_t *out, size_t max_frames)
{
    for (;;) {
        if (d->block_used >= d->block_size) {
            int r = decode_frame(d);
            if (r <= 0)
                return r;
        }
        uint32_t avail = d->block_size - d->block_used;
        if (d->skip > 0) {
            uint32_t drop = d->skip < avail ? (uint32_t)d->skip : avail;
            d->block_used += drop;
            d->skip -= drop;
            continue;
        }
        size_t n = avail < max_frames ? avail : max_frames;
        uint32_t bits = d->frame_bits;
        for (size_t i = 0; i < n; i++)
            for (unsigned c = 0; c < d->channels; c++)
                out[i * d->channels + c] = scale_sample(d->block[c][d->block_used + i], bits);
        d->block_used += (uint32_t)n;
        return (long)n;
    }
}

/*
 * Seek: the SEEKTABLE (if any) gives a frame at or before the target; else
 * we bisect the file - land somewhere, find the next frame, read its
 * sample number - until we are close, then decode forward and drop the
 * samples before the target.
 */
static int64_t flac_seek(struct decoder *d, uint64_t frame)
{
    if (d->total > 0 && frame >= d->total)
        frame = d->total;
    uint64_t lo = d->first_frame, hi = d->r->size;
    for (size_t i = 0; i < d->seek_count; i++)
        if (d->seek[i].sample <= frame && d->first_frame + d->seek[i].offset < hi &&
            d->first_frame + d->seek[i].offset > lo)
            lo = d->first_frame + d->seek[i].offset;
    /* Bisect between lo and hi for a frame starting at or before `frame`. */
    for (int round = 0; round < 32 && hi - lo > 64 * 1024; round++) {
        uint64_t mid = lo + (hi - lo) / 2;
        mr_seek(d->r, mid);
        d->block_used = d->block_size = 0;
        if (decode_frame(d) <= 0) {
            hi = mid;
            continue;
        }
        if (d->block_sample <= frame)
            lo = mid;
        else
            hi = mid;
    }
    mr_seek(d->r, lo);
    d->block_used = d->block_size = 0;
    d->skip = 0;
    if (decode_frame(d) <= 0) {
        d->decoded = frame;
        return (int64_t)frame;
    }
    if (d->block_sample > frame) {          /* landed after it: start over */
        mr_seek(d->r, d->first_frame);
        d->block_used = d->block_size = 0;
        if (decode_frame(d) <= 0)
            return (int64_t)frame;
    }
    d->skip = frame > d->block_sample ? frame - d->block_sample : 0;
    return (int64_t)frame;
}

static void flac_close(struct decoder *d)
{
    for (unsigned c = 0; c < DEC_MAX_CHANNELS; c++)
        free(d->block[c]);
    free(d->seek);
    free(d);
}

bool flac_stream_md5(const struct decoder *d, uint8_t out[16])
{
    memcpy(out, d->md5, 16);
    for (int i = 0; i < 16; i++)
        if (out[i] != 0)
            return true;
    return false;
}

const struct decoder_ops flac_decoder = { flac_open, flac_read, flac_seek, flac_close };
