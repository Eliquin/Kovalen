/*
 * jpeg.c - reading JPEG pictures: baseline and progressive.
 *
 * HOW A JPEG IS MADE (what we undo, last step first)
 *   1. The colours are turned into brightness (Y) and two colour
 *      differences (Cb, Cr). Eyes see detail in brightness far better
 *      than in colour, so Cb and Cr are usually stored at half the width
 *      (4:2:2) or half the width and height (4:2:0): "subsampling".
 *   2. Each channel is cut into 8x8 blocks, and each block is turned into
 *      64 frequencies with the DCT (discrete cosine transform): a flat
 *      average (the "DC" coefficient) and 63 patterns of growing detail
 *      ("AC" coefficients).
 *   3. The frequencies are divided by a quantisation table and rounded -
 *      that is where JPEG loses information: fine detail mostly becomes 0.
 *   4. The numbers, in zig-zag order (low frequencies first, so the zeros
 *      bunch up at the end), are Huffman coded: run lengths of zeros and
 *      value sizes as codes, the values' bits as they are.
 *
 * A BASELINE file stores each block completely, one after the other, in
 * "MCUs" (minimum coded units: the blocks of all channels that cover the
 * same 8x8, 16x8 or 16x16 pixels). A PROGRESSIVE file sends all blocks
 * several times ("scans"): first only the DC values (a blurry preview),
 * then bands of AC coefficients, then the missing low bits of them
 * ("successive approximation"). Its coefficients must all be kept until
 * the last scan; a baseline block can be turned into pixels at once.
 *
 * THE FILE is a list of MARKERS: 0xFF and a code byte, most followed by a
 * length and data - SOF (size and channels), DHT (Huffman tables), DQT
 * (quantisation tables), DRI (restart interval), SOS (start of a scan,
 * followed by the coded data), APPn (application data: EXIF, Adobe), EOI
 * (the end). In the coded data an 0xFF byte is written as 0xFF 0x00, so a
 * marker can always be found; RST0-7 markers every n MCUs let a decoder
 * resynchronise after damage, which we use: a bad stretch costs only the
 * blocks up to the next restart marker.
 *
 * WHAT WE DO with each 8x8 block: decode the coefficients, multiply them
 * back by the quantisation table, inverse DCT (an integer version, see
 * idct_block), add 128, and store the 64 samples in the channel's plane.
 * At the end, each output row is made from the planes: Cb and Cr scaled
 * up smoothly (each output pixel between the stored samples nearest to
 * it, weighted by distance: no blocky colour edges), converted to RGB,
 * and written where the EXIF orientation says.
 *
 * SCALED DECODING (options->scale_shift): at 1/8, a block's average is
 * its DC coefficient alone - no inverse DCT at all; at 1/2 and 1/4 the
 * block becomes 4x4 or 2x2 samples from its lowest frequencies. A
 * thumbnail of a 12-megapixel photo is many times faster this way.
 *
 * Supported: 8-bit baseline and extended Huffman (SOF0/1), progressive
 * (SOF2); 1 (grey), 3 (YCbCr, or RGB) and 4 channels (CMYK, YCCK - Adobe);
 * any sampling factors 1-4; restart markers; EXIF orientation.
 * MOTION JPEG (a USB camera's pictures; docs/CAMERA.md) leaves the
 * Huffman tables out and means the standard ones of JPEG Annex K.3:
 * a baseline scan that needs table 0 or 1 when the file gave none gets
 * those (libjpeg-turbo does the same for its MJPEG support; the tables
 * are the standard's, typed from ITU-T T.81 K.3).
 * Not supported (refused cleanly): 12-bit, lossless, hierarchical and
 * arithmetic-coded JPEGs (all very rare), and DNL (height 0 in SOF).
 */
#include "gfx/decode.h"
#include "lib/string.h"

#define MAX_COMPONENTS 4
#define MAX_SCANS      400          /* more is an attack, not a picture   */

/* Zig-zag position -> natural (row-major) position in the 8x8 block.
 * 16 extra entries keep a corrupt run from reading past the end. */
static const uint8_t zigzag[64 + 16] = {
     0,  1,  8, 16,  9,  2,  3, 10, 17, 24, 32, 25, 18, 11,  4,  5,
    12, 19, 26, 33, 40, 48, 41, 34, 27, 20, 13,  6,  7, 14, 21, 28,
    35, 42, 49, 56, 57, 50, 43, 36, 29, 22, 15, 23, 30, 37, 44, 51,
    58, 59, 52, 45, 38, 31, 39, 46, 53, 60, 61, 54, 47, 55, 62, 63,
    63, 63, 63, 63, 63, 63, 63, 63, 63, 63, 63, 63, 63, 63, 63, 63,
};

/* ------------------------------------------------------------ structures -- */

#define HUFF_FAST 9

struct huffman {
    bool     present;
    uint16_t fast[1 << HUFF_FAST];  /* length << 8 | symbol; 0 = longer    */
    int32_t  maxcode[18];           /* largest code of each length, -1: none */
    int32_t  mincode[17];
    uint16_t valptr[17];
    uint8_t  values[256];
    uint16_t count;
};

struct component {
    uint8_t  id, h, v, tq;          /* sampling factors, quant table       */
    uint8_t  dc_table, ac_table;
    uint32_t bw, bh;                /* blocks, padded to whole MCUs        */
    uint32_t bw_real, bh_real;      /* blocks that hold picture            */
    uint32_t width, height;         /* samples in the plane that count     */
    uint8_t  bs;                    /* samples per block side in the plane */
    uint8_t  uh, uv;                /* sampling factors at that size       */
    int32_t  dc_pred;               /* kept inside int16_t (dc_add)        */
    /* Progressive: the coefficients kept for each block - only the cn x
     * cn lowest frequencies a scaled decode uses (cn = bs: 8 at full
     * size, 4, 2, or 1, the DC alone), cn * cn per block; and for cn 2
     * and 4, nz: one bit per natural position for the others, which is
     * all a refining scan needs to know of them (whether they are zero
     * decides which bits of the data belong to which coefficient). */
    uint8_t  cn;
    int16_t *coefs;
    uint64_t *nz;
    uint8_t *plane;                 /* samples, (bw * bs) wide             */
    size_t   stride;
};

struct jbits {
    const uint8_t *p, *end;
    uint64_t buffer;                /* the next bit is bit 63              */
    int      count;
    int      marker;                /* the marker that stopped the data    */
    uint32_t zeros;                 /* zero bits fed in after the data
                                       stopped (a marker or the end)       */
};

/* How many bits past the end of its data a scan (or restart interval)
 * may read before it counts as over: none in a correct file (the coder
 * pads the last byte with 1 bits), a little slack for a decoder looking
 * ahead. Without this rule a scan whose data has ended decodes zero bits
 * for every block it has left: a 5 KB file claiming half a gigapixel and
 * 400 scans made billions of blocks of work (audit 15, r2 F1). */
#define OVERRUN_BITS 16

struct jpeg {
    const uint8_t *data;
    size_t   size;
    uint32_t width, height;         /* as stored, full size                */
    int      ncomp;
    struct component comp[MAX_COMPONENTS];
    int      hmax, vmax;
    uint32_t mcux, mcuy;            /* MCUs across and down                */
    bool     progressive, seen_sof;
    uint16_t qt[4][64];             /* natural order                       */
    bool     qt_present[4];
    struct huffman dc[4], ac[4];
    uint32_t restart_interval;
    int      adobe_transform;       /* -1 none, else 0/1/2                 */
    int      orientation;
    int      shift, bs;             /* scaled decoding: 1/2^shift; bs = 8 >> shift */
    uint32_t eobrun;
    bool     damaged;
    uint64_t work, work_limit;      /* blocks decoded, over all scans      */
    int      scans;
    const struct gfx_decode_options *options;
};

/* --------------------------------------------------------- the markers -- */

/* The marker at or after pos (skipping anything else, as a decoder must
 * after damage). Returns its code, with *pos just after it; -1 at the end. */
static int next_marker(const struct jpeg *j, size_t *pos)
{
    size_t i = *pos;
    while (i + 1 < j->size) {
        if (j->data[i] == 0xFF && j->data[i + 1] != 0x00 && j->data[i + 1] != 0xFF) {
            *pos = i + 2;
            return j->data[i + 1];
        }
        i++;
    }
    *pos = j->size;
    return -1;
}

/* The length-prefixed data of the marker segment at pos: *body and *len,
 * and pos moved past it. false if it doesn't fit. */
static bool segment(const struct jpeg *j, size_t *pos, const uint8_t **body, size_t *len)
{
    if (j->size - *pos < 2)
        return false;
    size_t n = dec_be16(j->data + *pos);
    if (n < 2 || n > j->size - *pos)
        return false;
    *body = j->data + *pos + 2;
    *len = n - 2;
    *pos += n;
    return true;
}

static int read_sof(struct jpeg *j, const uint8_t *b, size_t len, int marker)
{
    if (j->seen_sof)
        return GFX_IMAGE_CORRUPT;
    j->seen_sof = true;
    j->progressive = marker == 0xC2;
    if (len < 6)
        return GFX_IMAGE_CORRUPT;
    if (b[0] != 8)
        return GFX_IMAGE_UNSUPPORTED;               /* 12-bit samples */
    j->height = dec_be16(b + 1);
    j->width = dec_be16(b + 3);
    j->ncomp = b[5];
    if (j->height == 0)
        return GFX_IMAGE_UNSUPPORTED;               /* DNL: height later */
    if (j->width == 0)
        return GFX_IMAGE_CORRUPT;
    if (j->ncomp != 1 && j->ncomp != 3 && j->ncomp != 4)
        return GFX_IMAGE_UNSUPPORTED;
    if (len < 6 + 3 * (size_t)j->ncomp)
        return GFX_IMAGE_CORRUPT;
    j->hmax = j->vmax = 1;
    for (int i = 0; i < j->ncomp; i++) {
        struct component *c = &j->comp[i];
        c->id = b[6 + 3 * i];
        c->h = b[7 + 3 * i] >> 4;
        c->v = b[7 + 3 * i] & 15;
        c->tq = b[8 + 3 * i];
        if (c->h < 1 || c->h > 4 || c->v < 1 || c->v > 4 || c->tq > 3)
            return GFX_IMAGE_CORRUPT;
        if (c->h > j->hmax) j->hmax = c->h;
        if (c->v > j->vmax) j->vmax = c->v;
    }
    return GFX_IMAGE_OK;
}

static int read_dqt(struct jpeg *j, const uint8_t *b, size_t len)
{
    while (len > 0) {
        unsigned precision = b[0] >> 4, id = b[0] & 15;
        size_t need = 1 + 64 * (precision ? 2 : 1);
        if (id > 3 || precision > 1 || len < need)
            return GFX_IMAGE_CORRUPT;
        for (int i = 0; i < 64; i++) {
            uint16_t q = precision ? (uint16_t)dec_be16(b + 1 + 2 * i) : b[1 + i];
            j->qt[id][zigzag[i]] = q;
        }
        j->qt_present[id] = true;
        b += need;
        len -= need;
    }
    return GFX_IMAGE_OK;
}

/* Build a Huffman table from its code counts per length and values. */
static bool build_huffman(struct huffman *h, const uint8_t counts[16], const uint8_t *values,
                          unsigned total)
{
    memset(h, 0, sizeof *h);
    memcpy(h->values, values, total);
    h->count = (uint16_t)total;
    int32_t code = 0;
    unsigned k = 0;
    for (unsigned len = 1; len <= 16; len++) {
        unsigned n = counts[len - 1];
        h->valptr[len] = (uint16_t)k;
        h->mincode[len] = code;
        if (n == 0) {
            h->maxcode[len] = -1;
        } else {
            for (unsigned i = 0; i < n; i++, k++, code++) {
                /* All the codes of this length must fit in `len` bits. */
                if (code >= (1 << len))
                    return false;
                if (len <= HUFF_FAST) {
                    uint32_t first = (uint32_t)code << (HUFF_FAST - len);
                    for (uint32_t s = 0; s < (1u << (HUFF_FAST - len)); s++)
                        h->fast[first + s] = (uint16_t)(len << 8 | values[k]);
                }
            }
            h->maxcode[len] = code - 1;
        }
        code <<= 1;
    }
    h->maxcode[17] = 0x7FFFFFFF;
    h->present = true;
    return true;
}

/* ITU-T T.81 Annex K.3, tables K.3-K.6: the luminance (0) and
 * chrominance (1) DC and AC tables a Motion JPEG picture means when it
 * has no DHT. */
static const uint8_t std_dc_counts[2][16] = {
    { 0, 1, 5, 1, 1, 1, 1, 1, 1, 0, 0, 0, 0, 0, 0, 0 },
    { 0, 3, 1, 1, 1, 1, 1, 1, 1, 1, 1, 0, 0, 0, 0, 0 },
};
static const uint8_t std_dc_values[12] = { 0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11 };
static const uint8_t std_ac_counts[2][16] = {
    { 0, 2, 1, 3, 3, 2, 4, 3, 5, 5, 4, 4, 0, 0, 1, 0x7D },
    { 0, 2, 1, 2, 4, 4, 3, 4, 7, 5, 4, 4, 0, 1, 2, 0x77 },
};
static const uint8_t std_ac_values[2][162] = {
    { 0x01, 0x02, 0x03, 0x00, 0x04, 0x11, 0x05, 0x12, 0x21, 0x31, 0x41, 0x06, 0x13, 0x51, 0x61,
      0x07, 0x22, 0x71, 0x14, 0x32, 0x81, 0x91, 0xA1, 0x08, 0x23, 0x42, 0xB1, 0xC1, 0x15, 0x52,
      0xD1, 0xF0, 0x24, 0x33, 0x62, 0x72, 0x82, 0x09, 0x0A, 0x16, 0x17, 0x18, 0x19, 0x1A, 0x25,
      0x26, 0x27, 0x28, 0x29, 0x2A, 0x34, 0x35, 0x36, 0x37, 0x38, 0x39, 0x3A, 0x43, 0x44, 0x45,
      0x46, 0x47, 0x48, 0x49, 0x4A, 0x53, 0x54, 0x55, 0x56, 0x57, 0x58, 0x59, 0x5A, 0x63, 0x64,
      0x65, 0x66, 0x67, 0x68, 0x69, 0x6A, 0x73, 0x74, 0x75, 0x76, 0x77, 0x78, 0x79, 0x7A, 0x83,
      0x84, 0x85, 0x86, 0x87, 0x88, 0x89, 0x8A, 0x92, 0x93, 0x94, 0x95, 0x96, 0x97, 0x98, 0x99,
      0x9A, 0xA2, 0xA3, 0xA4, 0xA5, 0xA6, 0xA7, 0xA8, 0xA9, 0xAA, 0xB2, 0xB3, 0xB4, 0xB5, 0xB6,
      0xB7, 0xB8, 0xB9, 0xBA, 0xC2, 0xC3, 0xC4, 0xC5, 0xC6, 0xC7, 0xC8, 0xC9, 0xCA, 0xD2, 0xD3,
      0xD4, 0xD5, 0xD6, 0xD7, 0xD8, 0xD9, 0xDA, 0xE1, 0xE2, 0xE3, 0xE4, 0xE5, 0xE6, 0xE7, 0xE8,
      0xE9, 0xEA, 0xF1, 0xF2, 0xF3, 0xF4, 0xF5, 0xF6, 0xF7, 0xF8, 0xF9, 0xFA },
    { 0x00, 0x01, 0x02, 0x03, 0x11, 0x04, 0x05, 0x21, 0x31, 0x06, 0x12, 0x41, 0x51, 0x07, 0x61,
      0x71, 0x13, 0x22, 0x32, 0x81, 0x08, 0x14, 0x42, 0x91, 0xA1, 0xB1, 0xC1, 0x09, 0x23, 0x33,
      0x52, 0xF0, 0x15, 0x62, 0x72, 0xD1, 0x0A, 0x16, 0x24, 0x34, 0xE1, 0x25, 0xF1, 0x17, 0x18,
      0x19, 0x1A, 0x26, 0x27, 0x28, 0x29, 0x2A, 0x35, 0x36, 0x37, 0x38, 0x39, 0x3A, 0x43, 0x44,
      0x45, 0x46, 0x47, 0x48, 0x49, 0x4A, 0x53, 0x54, 0x55, 0x56, 0x57, 0x58, 0x59, 0x5A, 0x63,
      0x64, 0x65, 0x66, 0x67, 0x68, 0x69, 0x6A, 0x73, 0x74, 0x75, 0x76, 0x77, 0x78, 0x79, 0x7A,
      0x82, 0x83, 0x84, 0x85, 0x86, 0x87, 0x88, 0x89, 0x8A, 0x92, 0x93, 0x94, 0x95, 0x96, 0x97,
      0x98, 0x99, 0x9A, 0xA2, 0xA3, 0xA4, 0xA5, 0xA6, 0xA7, 0xA8, 0xA9, 0xAA, 0xB2, 0xB3, 0xB4,
      0xB5, 0xB6, 0xB7, 0xB8, 0xB9, 0xBA, 0xC2, 0xC3, 0xC4, 0xC5, 0xC6, 0xC7, 0xC8, 0xC9, 0xCA,
      0xD2, 0xD3, 0xD4, 0xD5, 0xD6, 0xD7, 0xD8, 0xD9, 0xDA, 0xE2, 0xE3, 0xE4, 0xE5, 0xE6, 0xE7,
      0xE8, 0xE9, 0xEA, 0xF2, 0xF3, 0xF4, 0xF5, 0xF6, 0xF7, 0xF8, 0xF9, 0xFA },
};

/* Give table `id` (0 or 1) of a class the standard's when the file gave
 * none (Motion JPEG). */
static void standard_table(struct jpeg *j, bool ac, unsigned id)
{
    if (id > 1)
        return;
    struct huffman *h = ac ? &j->ac[id] : &j->dc[id];
    if (h->present)
        return;
    if (ac)
        (void)build_huffman(h, std_ac_counts[id], std_ac_values[id], 162);
    else
        (void)build_huffman(h, std_dc_counts[id], std_dc_values, 12);
}

static int read_dht(struct jpeg *j, const uint8_t *b, size_t len)
{
    while (len > 0) {
        if (len < 17)
            return GFX_IMAGE_CORRUPT;
        unsigned cls = b[0] >> 4, id = b[0] & 15;
        unsigned total = 0;
        for (int i = 0; i < 16; i++)
            total += b[1 + i];
        if (cls > 1 || id > 3 || total > 256 || len < 17 + total)
            return GFX_IMAGE_CORRUPT;
        struct huffman *h = cls == 0 ? &j->dc[id] : &j->ac[id];
        if (!build_huffman(h, b + 1, b + 17, total))
            return GFX_IMAGE_CORRUPT;
        b += 17 + total;
        len -= 17 + total;
    }
    return GFX_IMAGE_OK;
}

/* The bits of APP1 (EXIF) and APP14 (Adobe) we need while decoding. */
static void read_app(struct jpeg *j, int marker, const uint8_t *b, size_t len)
{
    if (marker == 0xEE && len >= 12 && memcmp(b, "Adobe", 5) == 0)
        j->adobe_transform = b[11];
    if (marker == 0xE1 && len >= 6 && memcmp(b, "Exif\0\0", 6) == 0 && j->orientation == 0) {
        struct gfx_exif exif;
        if (gfx_exif_parse(b + 6, len - 6, &exif) && exif.orientation >= 1 &&
            exif.orientation <= 8)
            j->orientation = exif.orientation;
    }
}

/* Read markers from *pos up to the first SOS (*pos then just after the
 * SOS marker) or, with `header_only`, up to the SOF. */
static int read_markers(struct jpeg *j, size_t *pos, bool header_only)
{
    for (;;) {
        int m = next_marker(j, pos);
        if (m < 0)
            return GFX_IMAGE_TRUNCATED;
        if (m == 0xD8 || (m >= 0xD0 && m <= 0xD7) || m == 0x01)
            continue;                       /* no length: nothing to read */
        if (m == 0xD9)
            return GFX_IMAGE_TRUNCATED;     /* EOI before any picture */
        if (m == 0xDA) {
            if (!j->seen_sof)
                return GFX_IMAGE_CORRUPT;
            return GFX_IMAGE_OK;
        }
        const uint8_t *b;
        size_t len;
        if (!segment(j, pos, &b, &len))
            return GFX_IMAGE_TRUNCATED;
        int r = GFX_IMAGE_OK;
        if (m == 0xC0 || m == 0xC1 || m == 0xC2) {
            r = read_sof(j, b, len, m);
            if (r == GFX_IMAGE_OK && header_only)
                return r;
        } else if (m == 0xC3 || (m >= 0xC5 && m <= 0xCF && m != 0xC8 && m != 0xCC)) {
            return GFX_IMAGE_UNSUPPORTED;   /* lossless, hierarchical, arithmetic */
        } else if (m == 0xC4) {
            r = read_dht(j, b, len);
        } else if (m == 0xDB) {
            r = read_dqt(j, b, len);
        } else if (m == 0xDD) {
            if (len < 2)
                return GFX_IMAGE_CORRUPT;
            j->restart_interval = dec_be16(b);
        } else if (m >= 0xE0 && m <= 0xEF) {
            read_app(j, m, b, len);
        }
        if (r < 0)
            return r;
    }
}

static int start(struct jpeg *j, const uint8_t *d, size_t n, size_t *pos, bool header_only)
{
    memset(j, 0, sizeof *j);
    j->data = d;
    j->size = n;
    j->adobe_transform = -1;
    if (n < 4 || d[0] != 0xFF || d[1] != 0xD8 || d[2] != 0xFF)
        return GFX_IMAGE_UNKNOWN;
    *pos = 2;
    return read_markers(j, pos, header_only);
}

/* ---------------------------------------------------------------- info -- */

static void color_name(const struct jpeg *j, char *out, size_t size)
{
    if (j->ncomp == 1) {
        strlcpy(out, "Greyscale", size);
        return;
    }
    if (j->ncomp == 4) {
        strlcpy(out, j->adobe_transform == 2 ? "YCCK" : "CMYK", size);
        return;
    }
    bool rgb = j->adobe_transform == 0 ||
               (j->comp[0].id == 'R' && j->comp[1].id == 'G' && j->comp[2].id == 'B');
    if (rgb) {
        strlcpy(out, "RGB", size);
        return;
    }
    const struct component *y = &j->comp[0], *cb = &j->comp[1], *cr = &j->comp[2];
    const char *sub = NULL;
    if (cb->h == cr->h && cb->v == cr->v && cb->h == 1 && cb->v == 1) {
        if (y->h == 1 && y->v == 1) sub = "4:4:4";
        else if (y->h == 2 && y->v == 1) sub = "4:2:2";
        else if (y->h == 2 && y->v == 2) sub = "4:2:0";
        else if (y->h == 1 && y->v == 2) sub = "4:4:0";
        else if (y->h == 4 && y->v == 1) sub = "4:1:1";
    }
    strlcpy(out, "YCbCr", size);
    if (sub != NULL && size >= 12) {
        out[5] = ' ';
        strlcpy(out + 6, sub, size - 6);
    }
}

static void fill_info(const struct jpeg *j, struct gfx_image_info *info, int orientation)
{
    memset(info, 0, sizeof *info);
    info->format = GFX_FORMAT_JPEG;
    info->stored_width = (int32_t)j->width;
    info->stored_height = (int32_t)j->height;
    bool swap = orientation >= 5;
    info->width = swap ? info->stored_height : info->stored_width;
    info->height = swap ? info->stored_width : info->stored_height;
    info->bit_depth = 8;
    info->channels = (uint8_t)j->ncomp;
    info->orientation = (uint8_t)(orientation ? orientation : 1);
    info->progressive = j->progressive;
    info->frame_count = 1;
    color_name(j, info->color, sizeof info->color);
}

int dec_jpeg_orientation(const uint8_t *d, size_t n)
{
    struct jpeg *j = dec_alloc(sizeof *j);
    if (j == NULL)
        return 1;
    size_t pos;
    int o = start(j, d, n, &pos, true) == GFX_IMAGE_OK && j->orientation ? j->orientation : 1;
    dec_free(j);
    return o;
}

int dec_jpeg_info(const uint8_t *d, size_t n, struct gfx_image_info *info)
{
    /* The structure is about 10 KB (Huffman tables): not on the stack. */
    struct jpeg *j = dec_alloc(sizeof *j);
    if (j == NULL)
        return GFX_IMAGE_NO_MEMORY;
    size_t pos;
    int r = start(j, d, n, &pos, true);
    if (r == GFX_IMAGE_OK)
        fill_info(j, info, j->orientation);
    dec_free(j);
    return r;
}

/* ---------------------------------------------------------------- bits -- */

/* Top the bit buffer up to more than 56 bits. 0xFF 0x00 is a data byte
 * 0xFF; any other 0xFF xx is a marker: the data stops there (zeros are
 * fed in) until the scan code deals with the marker. */
static void fill(struct jbits *b)
{
    while (b->count <= 56) {
        uint32_t byte = 0;
        bool data = false;
        if (b->marker == 0 && b->p < b->end) {
            byte = *b->p;
            if (byte != 0xFF) {
                b->p++;
                data = true;
            } else if (b->p + 1 >= b->end) {
                b->p = b->end;
                byte = 0;
            } else if (b->p[1] == 0x00) {
                b->p += 2;
                data = true;
            } else if (b->p[1] == 0xFF) {
                b->p++;                     /* a fill byte before a marker */
                continue;
            } else {
                b->marker = b->p[1];        /* p stays on the 0xFF */
                byte = 0;
            }
        }
        if (!data && b->zeros < 0x7FFFFFFF)
            b->zeros += 8;                  /* not data: padding */
        b->buffer |= (uint64_t)byte << (56 - b->count);
        b->count += 8;
    }
}

static inline uint32_t get_bits(struct jbits *b, int n)
{
    if (n == 0)
        return 0;
    if (b->count < n)
        fill(b);
    uint32_t v = (uint32_t)(b->buffer >> (64 - n));
    b->buffer <<= n;
    b->count -= n;
    return v;
}

static inline int get_bit(struct jbits *b)
{
    return (int)get_bits(b, 1);
}

/* Has the decoder used up more than OVERRUN_BITS of padding? (The bits
 * in the buffer come first from the data, then the padding.) */
static inline bool overrun(const struct jbits *b)
{
    return b->zeros > (uint32_t)b->count && b->zeros - (uint32_t)b->count > OVERRUN_BITS;
}

/* An n-bit value of a "size category": the bits as an unsigned number,
 * the lower half of the range standing for the negative values. */
static inline int32_t receive_extend(struct jbits *b, int n)
{
    if (n == 0)
        return 0;
    int32_t v = (int32_t)get_bits(b, n);
    return v < (1 << (n - 1)) ? v - (1 << n) + 1 : v;
}

/* The next Huffman-coded symbol, or -1 for a code no symbol has. */
static inline int decode(struct jbits *b, const struct huffman *h)
{
    if (b->count < 16)
        fill(b);
    uint16_t e = h->fast[b->buffer >> (64 - HUFF_FAST)];
    if (e != 0) {
        int len = e >> 8;
        b->buffer <<= len;
        b->count -= len;
        return e & 0xFF;
    }
    for (int len = HUFF_FAST + 1; len <= 16; len++) {
        int32_t code = (int32_t)(b->buffer >> (64 - len));
        if (code <= h->maxcode[len]) {
            int32_t index = h->valptr[len] + code - h->mincode[len];
            if (index < 0 || index >= h->count)
                return -1;
            b->buffer <<= len;
            b->count -= len;
            return h->values[index];
        }
    }
    return -1;
}

/* ---------------------------------------------------------------- IDCT -- */

/*
 * The inverse DCT of one block. The 2-D transform is done as 1-D
 * transforms of the 8 columns, then of the 8 rows. Each 1-D transform
 *
 *     x[n] = sum over k of C(k)/2 * X[k] * cos((2n + 1) k pi / 16)
 *
 * is split into the even and the odd frequencies: x[n] = e[n] + o[n] and
 * x[7 - n] = e[n] - o[n], because the cosines of even k are symmetric
 * around the middle and those of odd k antisymmetric. The even half is a
 * 4-point transform (of X0, X2, X4, X6) and the odd half four sums of
 * four products. All in integers: the cosines are scaled by 2^13.
 *
 * Most columns of a real photo have only a DC value (the rest quantised
 * to 0); they are recognised and done with one multiply.
 */
#define CB 13                   /* constant bits                          */
#define P1 2                    /* extra bits kept between the passes     */
#define C(x) ((int32_t)((x) * (1 << CB) + 0.5))
/* C(k)/2 * cos(m pi / 16) for the needed m, i.e. cos(m pi / 16) / 2 and
 * the DC's 1 / (2 sqrt 2). */
#define K_1  C(0.4903926402)    /* cos(1 pi/16) / 2 */
#define K_2  C(0.4619397663)    /* cos(2 pi/16) / 2 */
#define K_3  C(0.4157348062)
#define K_4  C(0.3535533906)    /* cos(4 pi/16) / 2 = 1 / (2 sqrt 2) */
#define K_5  C(0.2777851165)
#define K_6  C(0.1913417162)
#define K_7  C(0.0975451610)

static inline void idct_1d(int64_t x0, int64_t x1, int64_t x2, int64_t x3, int64_t x4,
                           int64_t x5, int64_t x6, int64_t x7, int64_t out[8])
{
    int64_t t0 = (x0 + x4) * K_4, t1 = (x0 - x4) * K_4;
    int64_t u0 = x2 * K_2 + x6 * K_6, u1 = x2 * K_6 - x6 * K_2;
    int64_t e0 = t0 + u0, e3 = t0 - u0, e1 = t1 + u1, e2 = t1 - u1;
    /* cos((2n+1) k pi / 16) for odd k, folded into the first quadrant. */
    int64_t o0 = x1 * K_1 + x3 * K_3 + x5 * K_5 + x7 * K_7;
    int64_t o1 = x1 * K_3 - x3 * K_7 - x5 * K_1 - x7 * K_5;
    int64_t o2 = x1 * K_5 - x3 * K_1 + x5 * K_7 + x7 * K_3;
    int64_t o3 = x1 * K_7 - x3 * K_5 + x5 * K_3 - x7 * K_1;
    out[0] = e0 + o0; out[7] = e0 - o0;
    out[1] = e1 + o1; out[6] = e1 - o1;
    out[2] = e2 + o2; out[5] = e2 - o2;
    out[3] = e3 + o3; out[4] = e3 - o3;
}

static inline uint8_t clamp255(int64_t v)
{
    return v < 0 ? 0 : v > 255 ? 255 : (uint8_t)v;
}

/* Dequantised coefficients (natural order) -> 8x8 samples. */
static void idct_block(const int32_t in[64], uint8_t *out, size_t stride)
{
    int32_t tmp[64];
    /* Columns. Result scaled by 2^P1. */
    for (int c = 0; c < 8; c++) {
        const int32_t *s = in + c;
        if (s[8] == 0 && s[16] == 0 && s[24] == 0 && s[32] == 0 && s[40] == 0 &&
            s[48] == 0 && s[56] == 0) {
            int32_t dc = (int32_t)(((int64_t)s[0] * K_4 + (1 << (CB - P1 - 1))) >> (CB - P1));
            for (int r = 0; r < 8; r++)
                tmp[r * 8 + c] = dc;
            continue;
        }
        int64_t o[8];
        idct_1d(s[0], s[8], s[16], s[24], s[32], s[40], s[48], s[56], o);
        for (int r = 0; r < 8; r++)
            tmp[r * 8 + c] = (int32_t)((o[r] + (1 << (CB - P1 - 1))) >> (CB - P1));
    }
    /* Rows: back to sample values, plus the 128 that was taken away. */
    const int shift = CB + P1;
    const int64_t bias = (int64_t)128 << shift | (int64_t)1 << (shift - 1);
    for (int r = 0; r < 8; r++, out += stride) {
        const int32_t *s = tmp + r * 8;
        int64_t o[8];
        if (s[1] == 0 && s[2] == 0 && s[3] == 0 && s[4] == 0 && s[5] == 0 && s[6] == 0 &&
            s[7] == 0) {
            uint8_t v = clamp255(((int64_t)s[0] * K_4 + bias) >> shift);
            memset(out, v, 8);
            continue;
        }
        idct_1d(s[0], s[1], s[2], s[3], s[4], s[5], s[6], s[7], o);
        for (int i = 0; i < 8; i++)
            out[i] = clamp255((o[i] + bias) >> shift);
    }
}

/*
 * Reduced inverse DCTs for scaled decoding: n x n samples (n = 4 or 2)
 * from the n x n lowest frequencies, evaluating the same cosine sums at
 * the centres of the n bigger pixels. The tables hold C(k)/2 *
 * cos((2m+1) k pi / (2n)) scaled by 2^CB, times 8/n... see reduced_table.
 */
static int32_t reduced4[4][4], reduced2[2][2];
static bool reduced_ready;

static void reduced_tables(void)
{
    if (reduced_ready)
        return;
    for (int n = 2; n <= 4; n += 2) {
        for (int m = 0; m < n; m++) {
            for (int k = 0; k < n; k++) {
                float angle = (float)((2 * m + 1) * k) * 3.14159265f / (float)(2 * n);
                float scale = k == 0 ? 0.70710678f : 1.0f;
                int32_t v = (int32_t)(gfx_cos(angle) * scale * 0.5f * (float)(1 << CB) +
                                      (gfx_cos(angle) >= 0 ? 0.5f : -0.5f));
                if (n == 4) reduced4[m][k] = v;
                else        reduced2[m][k] = v;
            }
        }
    }
    reduced_ready = true;
}

/* n x n samples from coefficients in[] (natural 8x8 order). */
static void idct_reduced(const int32_t in[64], uint8_t *out, size_t stride, int n)
{
    int64_t tmp[16];
    const int32_t *t = n == 4 ? &reduced4[0][0] : &reduced2[0][0];
    for (int c = 0; c < n; c++)
        for (int m = 0; m < n; m++) {
            int64_t sum = 0;
            for (int k = 0; k < n; k++)
                sum += (int64_t)in[k * 8 + c] * t[m * n + k];
            tmp[m * n + c] = sum;
        }
    const int shift = 2 * CB;
    const int64_t bias = (int64_t)128 << shift | (int64_t)1 << (shift - 1);
    for (int m = 0; m < n; m++, out += stride)
        for (int x = 0; x < n; x++) {
            int64_t sum = 0;
            for (int k = 0; k < n; k++)
                sum += tmp[m * n + k] * t[x * n + k];
            out[x] = clamp255((sum + bias) >> shift);
        }
}

/* Turn one block of (not yet dequantised) coefficients into samples. */
static void block_to_samples(const struct jpeg *j, const struct component *c,
                             const int16_t *coef, uint32_t bx, uint32_t by)
{
    const uint16_t *q = j->qt[c->tq];
    uint8_t *out = c->plane + (size_t)by * c->bs * c->stride + (size_t)bx * c->bs;
    if (c->bs == 1) {
        int32_t dc = coef[0] * q[0];
        *out = clamp255(128 + ((dc + (dc >= 0 ? 4 : -4)) / 8));
        return;
    }
    int32_t d[64];
    int32_t any_ac = 0;
    for (int i = 0; i < 64; i++) {
        int32_t v = coef[i] * q[i];
        /* Real coefficients are within +-2^11; clamping keeps hostile
         * ones from overflowing the arithmetic. */
        d[i] = v < -32768 ? -32768 : v > 32767 ? 32767 : v;
        any_ac |= i > 0 ? coef[i] : 0;
    }
    if (any_ac == 0) {
        /* A flat block (common: sky, walls): every sample is the DC. */
        int32_t dc = d[0];
        uint8_t v = clamp255(128 + ((dc + (dc >= 0 ? 4 : -4)) / 8));
        for (int r = 0; r < c->bs; r++)
            memset(out + (size_t)r * c->stride, v, c->bs);
        return;
    }
    if (c->bs == 8)
        idct_block(d, out, c->stride);
    else
        idct_reduced(d, out, c->stride, c->bs);
}

/* ------------------------------------------------------------ planes -- */

/*
 * Lay the planes out (sizes only) and add up the memory the decode will
 * take: planes, kept coefficients, and the output's pixels and rows.
 * Nothing is allocated, so a picture over the memory limit is refused
 * before it costs anything.
 */
static int plan_planes(struct jpeg *j, uint32_t out_w, uint32_t out_h, uint64_t *bytes)
{
    j->mcux = (j->width + 8u * j->hmax - 1) / (8u * j->hmax);
    j->mcuy = (j->height + 8u * j->vmax - 1) / (8u * j->vmax);
    uint64_t total = sizeof *j + (uint64_t)out_w * out_h * 4;
    /* write_output's rows, mix and upsampling plans. */
    total += (uint64_t)out_w * (j->ncomp + 1) + 64 + ((uint64_t)out_w + 16) * 2 +
             (uint64_t)j->ncomp * out_w * 6;
    for (int i = 0; i < j->ncomp; i++) {
        struct component *c = &j->comp[i];
        if (!j->qt_present[c->tq])
            return GFX_IMAGE_CORRUPT;
        uint32_t cw = (j->width * c->h + j->hmax - 1) / j->hmax;
        uint32_t ch = (j->height * c->v + j->vmax - 1) / j->vmax;
        c->bw_real = (cw + 7) / 8;
        c->bh_real = (ch + 7) / 8;
        c->bw = j->mcux * c->h;
        c->bh = j->mcuy * c->v;
        /* Scaled down, a subsampled channel (Cb, Cr at half size) is
         * decoded at twice the block size of the others - 2x2 samples
         * where Y gets 1 - so it needs no scaling up: sharper colour,
         * and less work. */
        int k = j->hmax / c->h;
        c->bs = (uint8_t)j->bs;
        if (j->bs < 8 && j->hmax % c->h == 0 && j->vmax % c->v == 0 &&
            j->vmax / c->v == k && j->bs * k <= 8)
            c->bs = (uint8_t)(j->bs * k);
        c->uh = (uint8_t)(c->h * c->bs / j->bs);
        c->uv = (uint8_t)(c->v * c->bs / j->bs);
        c->width = (cw * c->bs + 7) / 8;
        c->height = (ch * c->bs + 7) / 8;
        c->stride = (size_t)c->bw * c->bs;
        c->cn = c->bs;
        uint64_t blocks = (uint64_t)c->bw * c->bh;
        total += (uint64_t)c->stride * c->bh * c->bs;
        if (j->progressive)
            total += blocks * c->cn * c->cn * sizeof(int16_t) +
                     (c->cn > 1 && c->cn < 8 ? blocks * sizeof(uint64_t) : 0);
    }
    *bytes = total;
    return GFX_IMAGE_OK;
}

static int allocate_planes(struct jpeg *j)
{
    for (int i = 0; i < j->ncomp; i++) {
        struct component *c = &j->comp[i];
        size_t bytes = c->stride * (size_t)c->bh * c->bs;
        c->plane = dec_alloc(bytes);
        if (c->plane == NULL)
            return GFX_IMAGE_NO_MEMORY;
        memset(c->plane, 128, bytes);       /* missing blocks: mid grey */
        if (j->progressive) {
            size_t blocks = (size_t)c->bw * c->bh;
            c->coefs = dec_zalloc(blocks * c->cn * c->cn * sizeof(int16_t));
            if (c->coefs == NULL)
                return GFX_IMAGE_NO_MEMORY;
            if (c->cn > 1 && c->cn < 8) {
                c->nz = dec_zalloc(blocks * sizeof(uint64_t));
                if (c->nz == NULL)
                    return GFX_IMAGE_NO_MEMORY;
            }
        }
    }
    return GFX_IMAGE_OK;
}

static void free_planes(struct jpeg *j)
{
    for (int i = 0; i < j->ncomp; i++) {
        dec_free(j->comp[i].plane);
        dec_free(j->comp[i].coefs);
        dec_free(j->comp[i].nz);
        j->comp[i].plane = NULL;
        j->comp[i].coefs = NULL;
        j->comp[i].nz = NULL;
    }
}

/* -------------------------------------------------------------- scans -- */

struct scan {
    int      count;                 /* components in this scan            */
    struct component *comp[MAX_COMPONENTS];
    int      ss, se, ah, al;        /* spectral band, approximation bits  */
};

/* Add a DC difference to the channel's prediction. The prediction is
 * only reset at restart markers, so a long run of hostile differences
 * would overflow it (undefined behaviour in C; audit 15, r2 F6). A real
 * DC value fits 16 bits with room to spare (8-bit samples: within
 * +-2^11 before the point transform); past that the data is corrupt, as
 * libjpeg-turbo also decides. */
static inline bool dc_add(struct component *c, int32_t diff)
{
    int32_t v = c->dc_pred + diff;          /* |dc_pred| <= 32767, |diff| < 2^16 */
    if (v < -32768 || v > 32767)
        return false;
    c->dc_pred = v;
    return true;
}

/* Decode one block of a scan. coef: the block's 64 coefficients (zeroed
 * for baseline, accumulated over scans for progressive). false = the
 * data is corrupt here. */
static bool decode_baseline_block(struct jpeg *j, struct jbits *b, struct component *c,
                                  int16_t coef[64])
{
    int t = decode(b, &j->dc[c->dc_table]);
    if (t < 0 || t > 11 || !dc_add(c, receive_extend(b, t)))
        return false;
    coef[0] = (int16_t)c->dc_pred;
    const struct huffman *ac = &j->ac[c->ac_table];
    for (int k = 1; k < 64; k++) {
        int rs = decode(b, ac);
        if (rs < 0)
            return false;
        int r = rs >> 4, s = rs & 15;
        if (s == 0) {
            if (r != 15)
                break;                      /* end of block */
            k += 15;
            continue;
        }
        k += r;
        if (k > 63)
            return false;
        coef[zigzag[k]] = (int16_t)receive_extend(b, s);
    }
    return true;
}

static bool decode_dc_first(struct jpeg *j, struct jbits *b, struct component *c,
                            int16_t coef[64], int al)
{
    int t = decode(b, &j->dc[c->dc_table]);
    if (t < 0 || t > 11 || !dc_add(c, receive_extend(b, t)))
        return false;
    coef[0] = (int16_t)((uint32_t)c->dc_pred << al);
    return true;
}

static bool decode_dc_refine(struct jbits *b, int16_t coef[64], int al)
{
    if (get_bit(b))
        coef[0] = (int16_t)(coef[0] | (1 << al));
    return true;
}

static bool decode_ac_first(struct jpeg *j, struct jbits *b, const struct scan *s,
                            int16_t coef[64])
{
    if (j->eobrun > 0) {
        j->eobrun--;
        return true;
    }
    const struct huffman *ac = &j->ac[s->comp[0]->ac_table];
    for (int k = s->ss; k <= s->se; k++) {
        int rs = decode(b, ac);
        if (rs < 0)
            return false;
        int r = rs >> 4, n = rs & 15;
        if (n == 0) {
            if (r < 15) {
                j->eobrun = (1u << r) - 1;
                if (r > 0)
                    j->eobrun += get_bits(b, r);
                break;
            }
            k += 15;
            continue;
        }
        k += r;
        if (k > 63)
            return false;
        coef[zigzag[k]] = (int16_t)((uint32_t)receive_extend(b, n) << s->al);
    }
    return true;
}

/* Successive approximation of AC coefficients: one more bit of every
 * coefficient that is already non-zero, and new coefficients of +-1
 * (shifted) at positions that were zero. */
static bool decode_ac_refine(struct jpeg *j, struct jbits *b, const struct scan *s,
                             int16_t coef[64])
{
    int p1 = 1 << s->al, m1 = -(1 << s->al);
    int k = s->ss;
    const struct huffman *ac = &j->ac[s->comp[0]->ac_table];
    if (j->eobrun == 0) {
        for (; k <= s->se; k++) {
            int rs = decode(b, ac);
            if (rs < 0)
                return false;
            int r = rs >> 4, n = rs & 15, value = 0;
            if (n != 0) {
                value = get_bit(b) ? p1 : m1;   /* n must be 1 */
            } else if (r != 15) {
                j->eobrun = 1u << r;
                if (r > 0)
                    j->eobrun += get_bits(b, r);
                break;
            }
            /* Skip r zero coefficients (refining the non-zero ones met
             * on the way), then place the new one. */
            while (k <= s->se) {
                int16_t *c = &coef[zigzag[k]];
                if (*c != 0) {
                    if (get_bit(b) && (*c & p1) == 0)
                        *c = (int16_t)(*c >= 0 ? *c + p1 : *c + m1);
                } else {
                    if (r == 0) {
                        if (value != 0)
                            *c = (int16_t)value;
                        break;
                    }
                    r--;
                }
                k++;
            }
        }
    }
    if (j->eobrun > 0) {
        /* In an end-of-band run: only refine what is already non-zero. */
        for (; k <= s->se; k++) {
            int16_t *c = &coef[zigzag[k]];
            if (*c != 0 && get_bit(b) && (*c & p1) == 0)
                *c = (int16_t)(*c >= 0 ? *c + p1 : *c + m1);
        }
        j->eobrun--;
    }
    return true;
}

static bool decode_block(struct jpeg *j, struct jbits *b, const struct scan *s,
                         struct component *c, uint32_t bx, uint32_t by)
{
    j->work++;
    if (!j->progressive) {
        int16_t coef[64];
        memset(coef, 0, sizeof coef);
        bool ok = decode_baseline_block(j, b, c, coef);
        /* Even a block cut short shows what it had. */
        block_to_samples(j, c, coef, bx, by);
        return ok;
    }
    size_t block = (size_t)by * c->bw + bx;
    int16_t *kept = c->coefs + block * c->cn * c->cn;
    if (s->ss == 0)                         /* the DC is always kept first */
        return s->ah == 0 ? decode_dc_first(j, b, c, kept, s->al)
                          : decode_dc_refine(b, kept, s->al);
    if (c->cn == 8)
        return s->ah == 0 ? decode_ac_first(j, b, s, kept) : decode_ac_refine(j, b, s, kept);
    /* A scaled channel (its AC scans are skipped at cn 1): the band's
     * coefficients as the decoders expect them - the kept ones, and for
     * the others 1 or 0 by their bit (only zero or not matters for them)
     * - then back. A block inside an end-of-band run of a first scan
     * reads nothing at all. */
    if (s->ah == 0 && j->eobrun > 0) {
        j->eobrun--;
        return true;
    }
    int16_t full[64];
    uint64_t nz = c->nz[block];
    int cn = c->cn;
    /* From ss to the end: a corrupt run may write past se (up to 63). */
    for (int k = s->ss; k < 64; k++) {
        int p = zigzag[k], row = p >> 3, col = p & 7;
        full[p] = row < cn && col < cn ? kept[row * cn + col] : (int16_t)(nz >> p & 1);
    }
    bool ok = s->ah == 0 ? decode_ac_first(j, b, s, full) : decode_ac_refine(j, b, s, full);
    for (int k = s->ss; k < 64; k++) {
        int p = zigzag[k], row = p >> 3, col = p & 7;
        if (row < cn && col < cn)
            kept[row * cn + col] = full[p];
        else if (full[p] != 0)
            nz |= 1ull << p;
        else
            nz &= ~(1ull << p);
    }
    c->nz[block] = nz;
    return ok;
}

static void reset_predictions(struct jpeg *j)
{
    for (int i = 0; i < j->ncomp; i++)
        j->comp[i].dc_pred = 0;
    j->eobrun = 0;
}

/*
 * At a restart point: the data must be at an RSTn marker. Normally it is
 * (the bit reader stopped there); after damage, look for the next one.
 * Returns how many restart intervals to skip (0 normally), or -1 if no
 * restart marker follows (the scan is over).
 */
static int restart(struct jpeg *j, struct jbits *b, int *expected)
{
    size_t pos = (size_t)(b->p - j->data);
    int m = b->marker;
    if (m >= 0xD0 && m <= 0xD7) {
        pos += 2;
    } else {
        /* Not where it should be: search. */
        j->damaged = true;
        m = next_marker(j, &pos);
        if (m < 0xD0 || m > 0xD7)
            return -1;
    }
    int skip = ((m - 0xD0) - *expected) & 7;
    if (skip != 0)
        j->damaged = true;
    *expected = ((m - 0xD0) + 1) & 7;
    b->p = j->data + pos;
    b->buffer = 0;
    b->count = 0;
    b->marker = 0;
    b->zeros = 0;
    reset_predictions(j);
    return skip;
}

/* The blocks of a scan, MCU by MCU, with restarts. */
static int decode_scan(struct jpeg *j, struct jbits *b, const struct scan *s)
{
    bool single = s->count == 1;
    struct component *c0 = s->comp[0];
    uint32_t across = single ? c0->bw_real : j->mcux;
    uint32_t down = single ? c0->bh_real : j->mcuy;
    uint64_t total = (uint64_t)across * down;
    uint32_t interval = j->restart_interval;
    int expected = 0;
    reset_predictions(j);
    for (uint64_t mcu = 0; mcu < total;) {
        if (j->work > j->work_limit) {
            j->damaged = true;
            return GFX_IMAGE_OK;
        }
        uint32_t mx = (uint32_t)(mcu % across), my = (uint32_t)(mcu / across);
        bool ok = true;
        if (single) {
            ok = decode_block(j, b, s, c0, mx, my);
        } else {
            for (int i = 0; i < s->count && ok; i++) {
                struct component *c = s->comp[i];
                for (int v = 0; v < c->v && ok; v++)
                    for (int h = 0; h < c->h && ok; h++)
                        ok = decode_block(j, b, s, c, mx * c->h + h, my * c->v + v);
            }
        }
        mcu++;
        /* Past the end of its data, the scan (or this restart interval)
         * is over: what is left of it is damage, not zero bits. */
        if (ok && overrun(b))
            ok = false;
        if (!ok) {
            j->damaged = true;
            if (interval == 0)
                return GFX_IMAGE_OK;        /* nothing to resynchronise on */
            /* Continue at the next restart marker. */
            mcu = (mcu + interval - 1) / interval * interval;
            if (mcu >= total)
                return GFX_IMAGE_OK;
            b->marker = 0;
            int skip = restart(j, b, &expected);
            if (skip < 0)
                return GFX_IMAGE_OK;
            mcu += (uint64_t)skip * interval;
            continue;
        }
        if (interval != 0 && mcu % interval == 0 && mcu < total) {
            fill(b);
            int skip = restart(j, b, &expected);
            if (skip < 0) {
                j->damaged = true;
                return GFX_IMAGE_OK;
            }
            mcu += (uint64_t)skip * interval;
        }
        if (mx == across - 1 && (my & 7) == 7 && !j->progressive &&
            !dec_progress(j->options, my, down))
            return GFX_IMAGE_CANCELLED;
    }
    return GFX_IMAGE_OK;
}

/* Read an SOS header at *pos and check it against the frame. */
static int read_sos(struct jpeg *j, size_t *pos, struct scan *s)
{
    const uint8_t *b;
    size_t len;
    if (!segment(j, pos, &b, &len))
        return GFX_IMAGE_TRUNCATED;
    if (len < 1)
        return GFX_IMAGE_CORRUPT;
    s->count = b[0];
    if (s->count < 1 || s->count > j->ncomp || len < 4 + 2 * (size_t)s->count)
        return GFX_IMAGE_CORRUPT;
    int blocks = 0;
    for (int i = 0; i < s->count; i++) {
        uint8_t id = b[1 + 2 * i], tables = b[2 + 2 * i];
        struct component *c = NULL;
        for (int k = 0; k < j->ncomp; k++)
            if (j->comp[k].id == id)
                c = &j->comp[k];
        if (c == NULL)
            return GFX_IMAGE_CORRUPT;
        for (int k = 0; k < i; k++)
            if (s->comp[k] == c)
                return GFX_IMAGE_CORRUPT;   /* named twice */
        c->dc_table = tables >> 4;
        c->ac_table = tables & 15;
        if (c->dc_table > 3 || c->ac_table > 3)
            return GFX_IMAGE_CORRUPT;
        s->comp[i] = c;
        blocks += c->h * c->v;
    }
    const uint8_t *t = b + 1 + 2 * s->count;
    s->ss = t[0];
    s->se = t[1];
    s->ah = t[2] >> 4;
    s->al = t[2] & 15;
    if (s->count > 1 && blocks > 10)
        return GFX_IMAGE_CORRUPT;           /* the standard's limit per MCU */
    if (j->progressive) {
        bool dc = s->ss == 0;
        if (s->se > 63 || s->ss > s->se || (dc && s->se != 0) || (!dc && s->count != 1) ||
            s->ah > 13 || s->al > 13)
            return GFX_IMAGE_CORRUPT;
    } else {
        s->ss = 0;
        s->se = 63;
        s->ah = s->al = 0;
    }
    /* The tables this scan needs must exist. */
    for (int i = 0; i < s->count; i++) {
        struct component *c = s->comp[i];
        bool need_dc = !j->progressive || (s->ss == 0 && s->ah == 0);
        bool need_ac = !j->progressive || s->ss > 0;
        if (!j->progressive) {          /* Motion JPEG: the standard tables */
            if (need_dc)
                standard_table(j, false, c->dc_table);
            if (need_ac)
                standard_table(j, true, c->ac_table);
        }
        if ((need_dc && !j->dc[c->dc_table].present) || (need_ac && !j->ac[c->ac_table].present))
            return GFX_IMAGE_CORRUPT;
    }
    return GFX_IMAGE_OK;
}

/* All scans, from the first SOS (*pos just after its marker) to EOI. */
static int decode_scans(struct jpeg *j, size_t pos)
{
    for (;;) {
        struct scan s;
        int r = read_sos(j, &pos, &s);
        if (r < 0) {
            if (j->scans == 0)
                return r;
            j->damaged = true;              /* keep what the earlier scans gave */
            return GFX_IMAGE_OK;
        }
        if (++j->scans > MAX_SCANS) {
            j->damaged = true;
            return GFX_IMAGE_OK;
        }
        /* A channel decoded at 1/8 needs only its DC values: its AC
         * scans are skipped. (Not at other sizes: a refining scan
         * needs every earlier scan of its band.) */
        bool skip = j->progressive && s.ss > 0 && s.comp[0]->bs == 1;
        struct jbits b = { .p = j->data + pos, .end = j->data + j->size };
        if (!skip) {
            r = decode_scan(j, &b, &s);
            if (r < 0)
                return r;
            if (b.marker == 0 && b.p >= b.end)
                j->damaged = true;          /* the data ended in the scan */
            pos = (size_t)(b.p - j->data);
        }
        if (j->progressive && !dec_progress(j->options, (uint64_t)j->scans, 10))
            return GFX_IMAGE_CANCELLED;
        /* Next: more tables, another scan, or the end. */
        for (;;) {
            int m = next_marker(j, &pos);
            if (m < 0) {
                /* No EOI. A baseline scan that was complete is fine; a
                 * progressive file may be missing its later scans. */
                if (j->progressive)
                    j->damaged = true;
                return GFX_IMAGE_OK;
            }
            if (m == 0xD9)
                return GFX_IMAGE_OK;
            if (m == 0xDA)
                break;
            if (m >= 0xD0 && m <= 0xD7)
                continue;
            const uint8_t *body;
            size_t len;
            if (!segment(j, &pos, &body, &len)) {
                j->damaged = true;
                return GFX_IMAGE_OK;
            }
            if (m == 0xC4)
                r = read_dht(j, body, len);
            else if (m == 0xDB)
                r = read_dqt(j, body, len);
            else if (m == 0xDD && len >= 2)
                j->restart_interval = dec_be16(body);
            if (r < 0) {
                j->damaged = true;
                return GFX_IMAGE_OK;
            }
        }
    }
}

/* Progressive: every block's coefficients -> samples, once at the end. */
static int progressive_to_samples(struct jpeg *j)
{
    for (int i = 0; i < j->ncomp; i++) {
        struct component *c = &j->comp[i];
        int cn = c->cn;
        for (uint32_t by = 0; by < c->bh_real; by++) {
            for (uint32_t bx = 0; bx < c->bw_real; bx++) {
                size_t block = (size_t)by * c->bw + bx;
                const int16_t *kept = c->coefs + block * cn * cn;
                if (cn == 8 || cn == 1) {
                    /* All 64, or the DC alone (all a 1/8 block reads). */
                    block_to_samples(j, c, kept, bx, by);
                    continue;
                }
                /* The kept n x n in their natural places; a coefficient
                 * that isn't kept but isn't zero marks the block as not
                 * flat (block_to_samples takes the IDCT path for it, as
                 * with all 64 kept: the same samples). */
                int16_t full[64];
                memset(full, 0, sizeof full);
                for (int r = 0; r < cn; r++)
                    for (int col = 0; col < cn; col++)
                        full[r * 8 + col] = kept[r * cn + col];
                if (c->nz[block] != 0)
                    full[63] = 1;
                block_to_samples(j, c, full, bx, by);
            }
            if ((by & 15) == 15 && !dec_progress(j->options, by, c->bh_real))
                return GFX_IMAGE_CANCELLED;
        }
    }
    return GFX_IMAGE_OK;
}

/* ------------------------------------------------------ colour output -- */

static int32_t cr_r[256], cb_b[256], cr_g[256], cb_g[256];
static uint8_t clamp_table[1024];           /* clamp_table[512 + v] = v in 0-255 */
static bool color_ready;

static void color_tables(void)
{
    if (color_ready)
        return;
    /* The JFIF formulas, in 16.16 fixed point:
     *   R = Y + 1.402 (Cr - 128)
     *   G = Y - 0.344136 (Cb - 128) - 0.714136 (Cr - 128)
     *   B = Y + 1.772 (Cb - 128)                                       */
    for (int i = 0; i < 256; i++) {
        int32_t x = i - 128;
        cr_r[i] = (91881 * x + 32768) >> 16;
        cb_b[i] = (116130 * x + 32768) >> 16;
        cr_g[i] = -46802 * x;
        cb_g[i] = -22554 * x + 32768;
    }
    for (int i = 0; i < 1024; i++)
        clamp_table[i] = (uint8_t)(i < 512 ? 0 : i > 767 ? 255 : i - 512);
    color_ready = true;
}

/* How one plane is scaled up to the output's width: for output column x,
 * the two plane columns around it and the weight (0-256) of the second. */
struct upsample {
    uint32_t *index;
    uint16_t *weight;
    bool      identity;             /* same width: no scaling             */
};

static bool plan_upsample(struct upsample *u, const struct component *c, int hmax,
                          uint32_t out_w)
{
    u->identity = c->uh == hmax;
    u->index = NULL;
    u->weight = NULL;
    if (u->identity)
        return true;
    u->index = dec_alloc(out_w * sizeof *u->index);
    u->weight = dec_alloc(out_w * sizeof *u->weight);
    if (u->index == NULL || u->weight == NULL)
        return false;
    /* Plane position of output pixel x's centre: ((2x+1) h - hmax) / (2 hmax). */
    int64_t den = 2 * (int64_t)hmax;
    for (uint32_t x = 0; x < out_w; x++) {
        int64_t num = (2 * (int64_t)x + 1) * c->uh - hmax;
        int64_t i0 = num >= 0 ? num / den : -((-num + den - 1) / den);
        int64_t w = ((num - i0 * den) * 256) / den;
        if (i0 < 0) {
            i0 = 0;
            w = 0;
        }
        if (i0 >= (int64_t)c->width - 1) {
            i0 = c->width - 1;
            w = 0;
        }
        u->index[x] = (uint32_t)i0;
        u->weight[x] = (uint16_t)w;
    }
    return true;
}

/* Output row y of component c, at the output's width, into row[]. */
static void component_row(const struct jpeg *j, const struct component *c,
                          const struct upsample *u, uint32_t y, uint32_t out_w,
                          uint16_t *mix, uint8_t *row)
{
    /* Vertical: between plane rows r0 and r0 + 1. */
    int64_t den = 2 * (int64_t)j->vmax;
    int64_t num = (2 * (int64_t)y + 1) * c->uv - j->vmax;
    int64_t r0 = num >= 0 ? num / den : -((-num + den - 1) / den);
    int64_t w = ((num - r0 * den) * 256) / den;
    if (c->uv == j->vmax) {
        r0 = y;
        w = 0;
    }
    if (r0 < 0) {
        r0 = 0;
        w = 0;
    }
    if (r0 >= (int64_t)c->height - 1) {
        r0 = c->height - 1;
        w = 0;
    }
    const uint8_t *a = c->plane + (size_t)r0 * c->stride;
    if (u->identity && w == 0) {
        memcpy(row, a, out_w);
        return;
    }
    const uint8_t *b = w ? a + c->stride : a;
    uint32_t n = u->identity ? out_w : c->width;
    for (uint32_t i = 0; i < n; i++)
        mix[i] = (uint16_t)(a[i] * (256 - w) + b[i] * w);
    if (u->identity) {
        for (uint32_t x = 0; x < out_w; x++)
            row[x] = (uint8_t)((mix[x] + 128) >> 8);
        return;
    }
    if (c->uh * 2 == j->hmax && n >= 2) {
        /* The usual case, half width: each sample makes two pixels, 3/4
         * of it and 1/4 of its neighbour on that side. */
        row[0] = (uint8_t)((mix[0] + 128) >> 8);
        uint32_t x = 1;
        for (uint32_t i = 0; i + 1 < n && x + 1 < out_w; i++, x += 2) {
            uint32_t m0 = mix[i] * 3, m1 = mix[i + 1] * 3;
            row[x] = (uint8_t)((m0 + mix[i + 1] + 512) >> 10);
            row[x + 1] = (uint8_t)((m1 + mix[i] + 512) >> 10);
        }
        for (; x < out_w; x++)
            row[x] = (uint8_t)((mix[n - 1] + 128) >> 8);
        return;
    }
    for (uint32_t x = 0; x < out_w; x++) {
        uint32_t i = u->index[x], f = u->weight[x];
        uint32_t i1 = f ? i + 1 : i;
        row[x] = (uint8_t)((mix[i] * (256 - f) + mix[i1] * f + 32768) >> 16);
    }
}

enum color_kind { COLOR_GREY, COLOR_YCC, COLOR_RGB, COLOR_CMYK, COLOR_CMYK_INVERTED, COLOR_YCCK };

static enum color_kind color_kind(const struct jpeg *j)
{
    if (j->ncomp == 1)
        return COLOR_GREY;
    if (j->ncomp == 3) {
        bool rgb = j->adobe_transform == 0 ||
                   (j->comp[0].id == 'R' && j->comp[1].id == 'G' && j->comp[2].id == 'B');
        return rgb ? COLOR_RGB : COLOR_YCC;
    }
    if (j->adobe_transform == 2)
        return COLOR_YCCK;
    /* Adobe's programs store CMYK inverted (0 = full ink). */
    return j->adobe_transform >= 0 ? COLOR_CMYK_INVERTED : COLOR_CMYK;
}

/* (The table lookups can't go out of range: y is 0-255 and each
 * difference term at most +-227.) */
static inline uint32_t ycc_pixel(int y, int cb, int cr)
{
    const uint8_t *limit = clamp_table + 512;
    return 0xFF000000u | (uint32_t)limit[y + cr_r[cr]] << 16 |
           (uint32_t)limit[y + ((cb_g[cb] + cr_g[cr]) >> 16)] << 8 | limit[y + cb_b[cb]];
}

/* One row of converted pixels, written every `sx` pixels from dst. */
static void convert_row(enum color_kind kind, uint8_t *const p[4], uint32_t w, uint32_t *dst,
                        ptrdiff_t sx)
{
    const uint8_t *p0 = p[0], *p1 = p[1], *p2 = p[2], *p3 = p[3];
    switch (kind) {
    case COLOR_GREY:
        for (uint32_t x = 0; x < w; x++, dst += sx)
            *dst = 0xFF000000u | (uint32_t)p0[x] * 0x010101u;
        return;
    case COLOR_RGB:
        for (uint32_t x = 0; x < w; x++, dst += sx)
            *dst = 0xFF000000u | (uint32_t)p0[x] << 16 | (uint32_t)p1[x] << 8 | p2[x];
        return;
    case COLOR_YCC:
        for (uint32_t x = 0; x < w; x++, dst += sx)
            *dst = ycc_pixel(p0[x], p1[x], p2[x]);
        return;
    case COLOR_CMYK:
        for (uint32_t x = 0; x < w; x++, dst += sx) {
            uint32_t k = 255u - p3[x];
            *dst = 0xFF000000u | dec_mul255(255u - p0[x], k) << 16 |
                   dec_mul255(255u - p1[x], k) << 8 | dec_mul255(255u - p2[x], k);
        }
        return;
    case COLOR_CMYK_INVERTED:
        for (uint32_t x = 0; x < w; x++, dst += sx)
            *dst = 0xFF000000u | dec_mul255(p0[x], p3[x]) << 16 |
                   dec_mul255(p1[x], p3[x]) << 8 | dec_mul255(p2[x], p3[x]);
        return;
    case COLOR_YCCK:                        /* YCbCr of the inverted CMY */
        for (uint32_t x = 0; x < w; x++, dst += sx) {
            uint32_t c = ycc_pixel(p0[x], p1[x], p2[x]), k = p3[x];
            *dst = 0xFF000000u | dec_mul255(255u - (c >> 16 & 0xFF), k) << 16 |
                   dec_mul255(255u - (c >> 8 & 0xFF), k) << 8 | dec_mul255(255u - (c & 0xFF), k);
        }
        return;
    }
}

/* Write the pixels: rows from the planes, colours converted, positions
 * from the orientation. */
static int write_output(struct jpeg *j, struct gfx_surface *out, int orientation)
{
    uint32_t w = (j->width + (1u << j->shift) - 1) >> j->shift;
    uint32_t h = (j->height + (1u << j->shift) - 1) >> j->shift;
    struct upsample up[MAX_COMPONENTS];
    memset(up, 0, sizeof up);
    uint8_t *rows = dec_alloc((size_t)w * (j->ncomp + 1) + 64);
    uint16_t *mix = dec_alloc(((size_t)w + 16) * sizeof *mix);
    int r = rows != NULL && mix != NULL ? GFX_IMAGE_OK : GFX_IMAGE_NO_MEMORY;
    for (int i = 0; i < j->ncomp && r == GFX_IMAGE_OK; i++)
        if (!plan_upsample(&up[i], &j->comp[i], j->hmax, w))
            r = GFX_IMAGE_NO_MEMORY;
    if (r == GFX_IMAGE_OK) {
        color_tables();
        enum color_kind kind = color_kind(j);
        /* Where stored pixel (x, y) goes: start + x * sx + y * sy. */
        ptrdiff_t stride = out->stride, sx = 1, sy = stride, start0 = 0;
        int64_t W = w, H = h;
        switch (orientation) {
        case 2: start0 = W - 1;                      sx = -1;      sy = stride;  break;
        case 3: start0 = (H - 1) * stride + W - 1;   sx = -1;      sy = -stride; break;
        case 4: start0 = (H - 1) * stride;           sx = 1;       sy = -stride; break;
        case 5: start0 = 0;                          sx = stride;  sy = 1;       break;
        case 6: start0 = H - 1;                      sx = stride;  sy = -1;      break;
        case 7: start0 = (W - 1) * stride + H - 1;   sx = -stride; sy = -1;      break;
        case 8: start0 = (W - 1) * stride;           sx = -stride; sy = 1;       break;
        default: break;
        }
        uint8_t *comp_rows[4] = { rows, rows + w, rows + 2 * (size_t)w, rows + 3 * (size_t)w };
        for (uint32_t y = 0; y < h; y++) {
            for (int i = 0; i < j->ncomp; i++)
                component_row(j, &j->comp[i], &up[i], y, w, mix, comp_rows[i]);
            convert_row(kind, comp_rows, w, out->pixels + start0 + (ptrdiff_t)y * sy, sx);
            if ((y & 63) == 63 && !dec_progress(j->options, y, h)) {
                r = GFX_IMAGE_CANCELLED;
                break;
            }
        }
    }
    for (int i = 0; i < MAX_COMPONENTS; i++) {
        dec_free(up[i].index);
        dec_free(up[i].weight);
    }
    dec_free(rows);
    dec_free(mix);
    return r;
}

/* ------------------------------------------------------------ decoding -- */

int dec_jpeg_decode(const uint8_t *d, size_t n, const struct gfx_decode_options *o,
                    struct gfx_surface *out, struct gfx_image_info *info)
{
    struct jpeg *j = dec_alloc(sizeof *j);
    if (j == NULL)
        return GFX_IMAGE_NO_MEMORY;
    size_t pos;
    int r = start(j, d, n, &pos, false);
    if (r < 0) {
        dec_free(j);
        return r;
    }
    int orientation = o != NULL && o->keep_orientation ? 1 : (j->orientation ? j->orientation : 1);
    fill_info(j, info, j->orientation);
    j->options = o;
    j->shift = o != NULL ? (o->scale_shift > 3 ? 3 : o->scale_shift) : 0;
    j->bs = 8 >> j->shift;
    uint32_t w = (j->width + (1u << j->shift) - 1) >> j->shift;
    uint32_t h = (j->height + (1u << j->shift) - 1) >> j->shift;
    bool swap = orientation >= 5;
    if (!dec_size_ok(o, swap ? h : w, swap ? w : h) ||
        (uint64_t)j->width * j->height > 16ull * GFX_IMAGE_MAX_PIXELS) {
        dec_free(j);
        return GFX_IMAGE_TOO_LARGE;
    }
    reduced_tables();
    uint64_t need;
    r = plan_planes(j, w, h, &need);
    if (r == GFX_IMAGE_OK && !dec_memory_ok(o, need)) {
        dec_free(j);
        return GFX_IMAGE_TOO_LARGE;
    }
    /* A bound on the work a hostile file can cause: real progressive
     * files have about 10 scans; allow 64 passes over every block. */
    uint64_t blocks = 0;
    if (r == GFX_IMAGE_OK)
        r = allocate_planes(j);
    for (int i = 0; i < j->ncomp; i++)
        blocks += (uint64_t)j->comp[i].bw * j->comp[i].bh;
    j->work_limit = blocks * (j->progressive ? 64 : 4) + 64;
    if (r == GFX_IMAGE_OK)
        r = decode_scans(j, pos);
    if (r == GFX_IMAGE_OK && j->progressive)
        r = progressive_to_samples(j);
    if (r == GFX_IMAGE_OK && j->damaged && o != NULL && o->strict)
        r = GFX_IMAGE_CORRUPT;
    if (r == GFX_IMAGE_OK)
        r = dec_output(o, (int32_t)(swap ? h : w), (int32_t)(swap ? w : h), out);
    if (r == GFX_IMAGE_OK) {
        r = write_output(j, out, orientation);
        if (r < 0)
            dec_output_free(o, out);
    }
    info->partial = r == GFX_IMAGE_OK && j->damaged;
    free_planes(j);
    dec_free(j);
    return r;
}
