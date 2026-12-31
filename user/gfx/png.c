/*
 * png.c - reading PNG pictures.
 *
 * A PNG file is an 8-byte signature and then CHUNKS: a length, a 4-letter
 * type, the data and a CRC-32 checksum of type and data. The ones that
 * matter for the picture:
 *
 *   IHDR  the size, bit depth, colour type and interlace method (first)
 *   PLTE  the palette of a colour-type-3 picture
 *   tRNS  transparency: alpha per palette entry, or ONE colour that is
 *         fully transparent in a grey or RGB picture
 *   IDAT  the pixels, zlib-compressed (often split over several chunks:
 *         joined, they are one zlib stream)
 *   IEND  the end
 *
 * A chunk type starting with a capital letter is "critical": a decoder
 * that doesn't know it must give up. Lower case means "ancillary" (text,
 * gamma, time...): safe to skip, which we do.
 *
 * THE PIXELS
 * Unpacked, the data is the rows of the picture, each preceded by a
 * FILTER byte. A filter replaces each byte by its difference from a
 * neighbour (left, above, their average, or the "Paeth" predictor -
 * whichever of left, above and above-left is closest to left + above -
 * above-left), which makes the data compress better. Decoding adds the
 * neighbour back, row by row ("unfiltering").
 *
 * Samples are 1, 2, 4, 8 or 16 bits; small ones are packed several to a
 * byte (first pixel in the high bits), 16-bit ones are big-endian. We
 * turn everything into 8 bits per channel: v * 255 / (2^depth - 1),
 * rounded (1 bit: 0 or 255; 2 bits: x 85; 4 bits: x 17).
 *
 * ADAM7 INTERLACING stores the picture as seven smaller pictures, each
 * filling in more pixels of an 8x8 grid (1 pixel per 8x8, then 1 more,
 * then 2, 4, 8...), so a slow download shows a rough picture early. Each
 * pass has its own rows and filters; we unpack all, then scatter each
 * pass's pixels to their places.
 *
 * DAMAGED FILES
 * A wrong CRC or Adler-32 checksum, or data that ends early: by default
 * we keep every row that could be unpacked and say the picture is
 * partial (the rest stays transparent); with options->strict, it is an
 * error. Out-of-range palette indexes show black. Bad headers are always
 * an error.
 */
#include "gfx/decode.h"
#include "gfx/inflate.h"
#include "lib/string.h"

static const uint8_t signature[8] = { 0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A };

#define TYPE(a, b, c, d) ((uint32_t)(a) << 24 | (uint32_t)(b) << 16 | (uint32_t)(c) << 8 | (d))
#define IHDR TYPE('I', 'H', 'D', 'R')
#define PLTE TYPE('P', 'L', 'T', 'E')
#define TRNS TYPE('t', 'R', 'N', 'S')
#define IDAT TYPE('I', 'D', 'A', 'T')
#define IEND TYPE('I', 'E', 'N', 'D')

/* Everything we learn from the chunks. */
struct png {
    const uint8_t *data;
    size_t   size;
    uint32_t width, height;
    uint8_t  depth, color_type, interlace;
    uint8_t  channels;              /* samples per pixel                  */
    uint32_t palette[256];          /* straight 0xAARRGGBB                */
    uint32_t palette_count;
    bool     has_trns;
    uint16_t trns[3];               /* the transparent grey / RGB sample  */
    size_t   idat_total;            /* bytes in all IDAT chunks           */
    uint32_t idat_chunks;
    const uint8_t *first_idat;
    bool     bad_crc;               /* a critical chunk's CRC was wrong   */
};

/* ------------------------------------------------------------- chunks -- */

struct chunk {
    uint32_t type, length;
    const uint8_t *body;
    bool crc_ok;
};

/* The chunk at *pos (moved past it). false at the end of the data or
 * for a chunk that doesn't fit in it. */
static bool next_chunk(const struct png *p, size_t *pos, struct chunk *c)
{
    if (p->size - *pos < 12)
        return false;
    const uint8_t *h = p->data + *pos;
    c->length = dec_be32(h);
    c->type = dec_be32(h + 4);
    if (c->length > 0x7FFFFFFFu || c->length > p->size - *pos - 12)
        return false;
    c->body = h + 8;
    c->crc_ok = gfx_crc32(0, h + 4, (size_t)c->length + 4) == dec_be32(h + 8 + c->length);
    *pos += (size_t)c->length + 12;
    return true;
}

static bool is_critical(uint32_t type)
{
    return !(type & 0x20000000u);
}

/* Check IHDR's values: the size, and an allowed depth for the colour type. */
static int read_header(struct png *p, const struct chunk *c)
{
    if (c->type != IHDR || c->length != 13)
        return GFX_IMAGE_CORRUPT;
    const uint8_t *b = c->body;
    p->width = dec_be32(b);
    p->height = dec_be32(b + 4);
    p->depth = b[8];
    p->color_type = b[9];
    p->interlace = b[12];
    if (p->width == 0 || p->height == 0 || p->width > 0x7FFFFFFFu || p->height > 0x7FFFFFFFu)
        return GFX_IMAGE_CORRUPT;
    if (b[10] != 0 || b[11] != 0 || p->interlace > 1)
        return GFX_IMAGE_UNSUPPORTED;
    unsigned d = p->depth;
    switch (p->color_type) {
    case 0:  p->channels = 1; if (d != 1 && d != 2 && d != 4 && d != 8 && d != 16) return GFX_IMAGE_CORRUPT; break;
    case 2:  p->channels = 3; if (d != 8 && d != 16) return GFX_IMAGE_CORRUPT; break;
    case 3:  p->channels = 1; if (d != 1 && d != 2 && d != 4 && d != 8) return GFX_IMAGE_CORRUPT; break;
    case 4:  p->channels = 2; if (d != 8 && d != 16) return GFX_IMAGE_CORRUPT; break;
    case 6:  p->channels = 4; if (d != 8 && d != 16) return GFX_IMAGE_CORRUPT; break;
    default: return GFX_IMAGE_CORRUPT;
    }
    return GFX_IMAGE_OK;
}

static void read_palette(struct png *p, const struct chunk *c)
{
    p->palette_count = c->length / 3;
    if (p->palette_count > 256)
        p->palette_count = 256;
    for (uint32_t i = 0; i < p->palette_count; i++) {
        const uint8_t *e = c->body + i * 3;
        p->palette[i] = 0xFF000000u | (uint32_t)e[0] << 16 | (uint32_t)e[1] << 8 | e[2];
    }
}

static void read_transparency(struct png *p, const struct chunk *c)
{
    if (p->color_type == 3) {
        uint32_t n = c->length < p->palette_count ? c->length : p->palette_count;
        for (uint32_t i = 0; i < n; i++)
            p->palette[i] = (p->palette[i] & 0x00FFFFFFu) | (uint32_t)c->body[i] << 24;
        p->has_trns = n > 0;
    } else if (p->color_type == 0 && c->length >= 2) {
        p->trns[0] = (uint16_t)dec_be16(c->body);
        p->has_trns = true;
    } else if (p->color_type == 2 && c->length >= 6) {
        for (int i = 0; i < 3; i++)
            p->trns[i] = (uint16_t)dec_be16(c->body + 2 * i);
        p->has_trns = true;
    }
}

/* Walk the chunks up to IEND, reading everything but the pixels. With
 * `all` false, stop at the first IDAT (enough for gfx_image_info). */
static int read_chunks(struct png *p, const uint8_t *d, size_t n, bool all, bool strict)
{
    memset(p, 0, sizeof *p);
    p->data = d;
    p->size = n;
    if (n < 8 || memcmp(d, signature, 8) != 0)
        return GFX_IMAGE_UNKNOWN;
    size_t pos = 8;
    struct chunk c;
    if (!next_chunk(p, &pos, &c))
        return GFX_IMAGE_TRUNCATED;
    int r = read_header(p, &c);
    if (r < 0)
        return r;
    if (!c.crc_ok && strict)
        return GFX_IMAGE_CORRUPT;
    bool seen_end = false;
    while (next_chunk(p, &pos, &c)) {
        if (!c.crc_ok) {
            if (!is_critical(c.type))
                continue;                   /* a damaged extra: ignore it */
            if (strict)
                return GFX_IMAGE_CORRUPT;
            p->bad_crc = true;
        }
        if (c.type == IEND) {
            seen_end = true;
            break;
        }
        if (c.type == PLTE) {
            if (c.length % 3 != 0 || c.length == 0 || c.length > 768)
                return GFX_IMAGE_CORRUPT;
            if (p->idat_chunks == 0)
                read_palette(p, &c);
        } else if (c.type == TRNS) {
            if (p->idat_chunks == 0)
                read_transparency(p, &c);
        } else if (c.type == IDAT) {
            if (p->idat_chunks == 0)
                p->first_idat = c.body - 8;
            p->idat_chunks++;
            p->idat_total += c.length;
            if (!all)
                break;
        } else if (is_critical(c.type)) {
            return GFX_IMAGE_UNSUPPORTED;   /* a critical chunk we don't know */
        }
    }
    if (p->color_type == 3 && p->palette_count == 0)
        return GFX_IMAGE_CORRUPT;
    if (p->idat_chunks == 0)
        return all ? GFX_IMAGE_TRUNCATED : GFX_IMAGE_OK;
    if (all && !seen_end && strict)
        return GFX_IMAGE_TRUNCATED;
    return GFX_IMAGE_OK;
}

static void fill_info(const struct png *p, struct gfx_image_info *info)
{
    static const char *const names[7] = {
        "Greyscale", "", "RGB", "Indexed colour", "Greyscale + alpha", "", "RGBA",
    };
    memset(info, 0, sizeof *info);
    info->format = GFX_FORMAT_PNG;
    info->width = info->stored_width = (int32_t)p->width;
    info->height = info->stored_height = (int32_t)p->height;
    info->bit_depth = p->depth;
    info->channels = p->color_type == 3 ? 3 : p->channels;
    info->orientation = 1;
    info->palette = p->color_type == 3;
    info->has_alpha = p->color_type == 4 || p->color_type == 6 || p->has_trns;
    info->interlaced = p->interlace == 1;
    info->frame_count = 1;
    strlcpy(info->color, names[p->color_type], sizeof info->color);
}

int dec_png_info(const uint8_t *d, size_t n, struct gfx_image_info *info)
{
    struct png p;
    int r = read_chunks(&p, d, n, false, false);
    if (r < 0)
        return r;
    fill_info(&p, info);
    return GFX_IMAGE_OK;
}

/* ------------------------------------------------------------- passes -- */

struct pass {
    uint32_t x0, y0, dx, dy;        /* where its pixels go                */
    uint32_t width, height;         /* its own size (0 = empty)           */
    size_t   row_bytes;             /* without the filter byte            */
    size_t   offset;                /* where its rows start in the data   */
};

/* The passes of the picture (1, or 7 for Adam7) and the unpacked size. */
static size_t plan_passes(const struct png *p, struct pass *passes, int *count)
{
    static const uint8_t adam7[7][4] = {
        { 0, 0, 8, 8 }, { 4, 0, 8, 8 }, { 0, 4, 4, 8 }, { 2, 0, 4, 4 },
        { 0, 2, 2, 4 }, { 1, 0, 2, 2 }, { 0, 1, 1, 2 },
    };
    static const uint8_t whole[1][4] = { { 0, 0, 1, 1 } };
    const uint8_t (*grid)[4] = p->interlace ? adam7 : whole;
    *count = p->interlace ? 7 : 1;
    size_t total = 0;
    uint32_t bits = (uint32_t)p->depth * p->channels;
    for (int i = 0; i < *count; i++) {
        struct pass *s = &passes[i];
        s->x0 = grid[i][0];
        s->y0 = grid[i][1];
        s->dx = grid[i][2];
        s->dy = grid[i][3];
        s->width = p->width > s->x0 ? (p->width - s->x0 + s->dx - 1) / s->dx : 0;
        s->height = p->height > s->y0 ? (p->height - s->y0 + s->dy - 1) / s->dy : 0;
        if (s->width == 0)
            s->height = 0;
        s->row_bytes = ((size_t)s->width * bits + 7) / 8;
        s->offset = total;
        total += (size_t)s->height * (s->row_bytes + 1);
    }
    return total;
}

/* --------------------------------------------------------- unfiltering -- */

/* The Paeth predictor: whichever of a (left), b (up) and c (up-left) is
 * nearest to a + b - c, ties going to a, then b. With p = a + b - c,
 * |p - a| = |b - c|, |p - b| = |a - c| and |p - c| = |a + b - 2c|. */
static inline uint8_t paeth(int a, int b, int c)
{
    int pa = b - c, pb = a - c, pc = a + b - 2 * c;
    pa = pa < 0 ? -pa : pa;
    pb = pb < 0 ? -pb : pb;
    pc = pc < 0 ? -pc : pc;
    if (pa <= pb && pa <= pc)
        return (uint8_t)a;
    return (uint8_t)(pb <= pc ? b : c);
}

/* Undo the filter of one row in place. `prior` is the row above (already
 * unfiltered) or NULL for the first. bpp = bytes per pixel, at least 1.
 * The first pixel has no left neighbour (0), so it gets its own loop.
 * false for a filter type that doesn't exist. */
static bool unfilter(uint8_t type, uint8_t *row, const uint8_t *prior, size_t n, size_t bpp)
{
    size_t first = bpp < n ? bpp : n;
    if (prior == NULL) {
        /* The first row: "up" is 0, so Up does nothing, Average halves
         * the left neighbour and Paeth picks it. */
        if (type == 2)
            return true;
        if (type == 3) {
            for (size_t i = bpp; i < n; i++)
                row[i] = (uint8_t)(row[i] + (row[i - bpp] >> 1));
            return true;
        }
        if (type == 4)
            type = 1;
    }
    switch (type) {
    case 0:
        return true;
    case 1:
        for (size_t i = bpp; i < n; i++)
            row[i] = (uint8_t)(row[i] + row[i - bpp]);
        return true;
    case 2:
        for (size_t i = 0; i < n; i++)
            row[i] = (uint8_t)(row[i] + prior[i]);
        return true;
    case 3:
        for (size_t i = 0; i < first; i++)
            row[i] = (uint8_t)(row[i] + (prior[i] >> 1));
        for (size_t i = bpp; i < n; i++)
            row[i] = (uint8_t)(row[i] + ((row[i - bpp] + prior[i]) >> 1));
        return true;
    case 4:
        for (size_t i = 0; i < first; i++)
            row[i] = (uint8_t)(row[i] + prior[i]);
        for (size_t i = bpp; i < n; i++)
            row[i] = (uint8_t)(row[i] + paeth(row[i - bpp], prior[i], prior[i - bpp]));
        return true;
    default:
        return false;
    }
}

/* ---------------------------------------------------------- converting -- */

/* Sample i of a row of `depth`-bit samples. */
static inline uint32_t sample(const uint8_t *row, size_t i, unsigned depth)
{
    switch (depth) {
    case 8:  return row[i];
    case 16: return dec_be16(row + 2 * i);
    case 1:  return (row[i >> 3] >> (7 - (i & 7))) & 1;
    case 2:  return (row[i >> 2] >> (6 - 2 * (i & 3))) & 3;
    default: return (row[i >> 1] >> (4 - 4 * (i & 1))) & 15;
    }
}

/* A sample of any depth as 8 bits, rounded. */
static inline uint32_t to8(uint32_t v, unsigned depth)
{
    switch (depth) {
    case 8:  return v;
    case 16: return (v * 255 + 32767) / 65535;
    case 1:  return v * 255;
    case 2:  return v * 85;
    default: return v * 17;
    }
}

/* One unfiltered row of a pass into its pixels of the picture. */
static void convert_row(const struct png *p, const struct pass *s, const uint8_t *row,
                        uint32_t y, struct gfx_surface *out)
{
    uint32_t *dst = out->pixels + (size_t)(s->y0 + y * s->dy) * (size_t)out->stride + s->x0;
    size_t step = s->dx;
    unsigned d = p->depth;
    for (uint32_t x = 0; x < s->width; x++, dst += step) {
        uint32_t r, g, b, a = 255;
        switch (p->color_type) {
        case 0: {
            uint32_t v = sample(row, x, d);
            r = g = b = to8(v, d);
            if (p->has_trns && v == p->trns[0])
                a = 0;
            break;
        }
        case 2: {
            uint32_t vr = sample(row, 3 * (size_t)x, d), vg = sample(row, 3 * (size_t)x + 1, d),
                     vb = sample(row, 3 * (size_t)x + 2, d);
            r = to8(vr, d);
            g = to8(vg, d);
            b = to8(vb, d);
            if (p->has_trns && vr == p->trns[0] && vg == p->trns[1] && vb == p->trns[2])
                a = 0;
            break;
        }
        case 3: {
            uint32_t i = sample(row, x, d);
            uint32_t c = i < p->palette_count ? p->palette[i] : 0xFF000000u;
            *dst = dec_pixel(c >> 16 & 0xFF, c >> 8 & 0xFF, c & 0xFF, c >> 24);
            continue;
        }
        case 4:
            r = g = b = to8(sample(row, 2 * (size_t)x, d), d);
            a = to8(sample(row, 2 * (size_t)x + 1, d), d);
            break;
        default:
            r = to8(sample(row, 4 * (size_t)x, d), d);
            g = to8(sample(row, 4 * (size_t)x + 1, d), d);
            b = to8(sample(row, 4 * (size_t)x + 2, d), d);
            a = to8(sample(row, 4 * (size_t)x + 3, d), d);
            break;
        }
        *dst = dec_pixel(r, g, b, a);
    }
}

/* Fast path for the most common kinds: 8-bit RGB and RGBA rows. */
static void convert_row_rgb8(const struct png *p, const struct pass *s, const uint8_t *row,
                             uint32_t y, struct gfx_surface *out)
{
    uint32_t *dst = out->pixels + (size_t)(s->y0 + y * s->dy) * (size_t)out->stride + s->x0;
    size_t step = s->dx;
    if (p->color_type == 6) {
        for (uint32_t x = 0; x < s->width; x++, row += 4, dst += step)
            *dst = dec_pixel(row[0], row[1], row[2], row[3]);
    } else {
        for (uint32_t x = 0; x < s->width; x++, row += 3, dst += step)
            *dst = 0xFF000000u | (uint32_t)row[0] << 16 | (uint32_t)row[1] << 8 | row[2];
    }
}

/* ------------------------------------------------------------ decoding -- */

/* All IDAT data as one block: in place when there is one chunk, else
 * copied together (*owned set: free it). */
static const uint8_t *join_idat(const struct png *p, uint8_t **owned)
{
    *owned = NULL;
    if (p->idat_chunks == 1)
        return p->first_idat + 8;
    uint8_t *joined = dec_alloc(p->idat_total);
    if (joined == NULL)
        return NULL;
    size_t pos = (size_t)(p->first_idat - p->data), used = 0;
    struct chunk c;
    while (used < p->idat_total && next_chunk(p, &pos, &c)) {
        if (c.type != IDAT || (!c.crc_ok && !is_critical(c.type)))
            continue;
        size_t n = c.length < p->idat_total - used ? c.length : p->idat_total - used;
        memcpy(joined + used, c.body, n);
        used += n;
    }
    *owned = joined;
    return joined;
}

int dec_png_decode(const uint8_t *d, size_t n, const struct gfx_decode_options *o,
                   struct gfx_surface *out, struct gfx_image_info *info)
{
    bool strict = o != NULL && o->strict;
    struct png *p = dec_alloc(sizeof *p);          /* 1 KB of palette: not on the stack */
    if (p == NULL)
        return GFX_IMAGE_NO_MEMORY;
    int r = read_chunks(p, d, n, true, strict);
    if (r < 0)
        goto done;
    fill_info(p, info);
    if (!dec_size_ok(o, p->width, p->height)) {
        r = GFX_IMAGE_TOO_LARGE;
        goto done;
    }

    struct pass passes[7];
    int pass_count;
    size_t raw_size = plan_passes(p, passes, &pass_count);
    /* Deflate makes at most 1032 bytes of each byte it reads (a length
     * code of 258 in a bit or two), so data that can't fill the rows
     * gets no room for them: a few hundred bytes of IDAT claiming a
     * 8192 x 4096 picture of 16-bit RGBA takes no 256 MB here (the rows
     * the data doesn't reach are damage, as for a cut-off file). */
    uint64_t can_make = (uint64_t)p->idat_total * 1032 + 1024;
    if (raw_size > can_make)
        raw_size = (size_t)can_make;
    uint64_t need = sizeof *p + (p->idat_chunks > 1 ? p->idat_total : 0) + raw_size +
                    (uint64_t)p->width * p->height * 4 + 16384;  /* + inflate's tables */
    if (!dec_memory_ok(o, need)) {
        r = GFX_IMAGE_TOO_LARGE;
        goto done;
    }
    uint8_t *joined;
    const uint8_t *zdata = join_idat(p, &joined);
    uint8_t *raw = zdata != NULL ? dec_alloc(raw_size) : NULL;
    if (raw == NULL) {
        dec_free(joined);
        r = GFX_IMAGE_NO_MEMORY;
        goto done;
    }
    size_t got = 0;
    int z = gfx_inflate(zdata, p->idat_total, raw, raw_size, &got, NULL, GFX_INFLATE_ZLIB);
    dec_free(joined);
    bool damaged = p->bad_crc || z == GFX_INFLATE_CHECKSUM ||
                   ((z == GFX_INFLATE_TRUNCATED || z == GFX_INFLATE_CORRUPT) && got < raw_size);
    if (z == GFX_INFLATE_NO_MEMORY || (damaged && strict) || got == 0) {
        dec_free(raw);
        r = z == GFX_INFLATE_NO_MEMORY ? GFX_IMAGE_NO_MEMORY
          : z == GFX_INFLATE_TRUNCATED ? GFX_IMAGE_TRUNCATED : GFX_IMAGE_CORRUPT;
        goto done;
    }
    r = dec_output(o, (int32_t)p->width, (int32_t)p->height, out);
    if (r < 0) {
        dec_free(raw);
        goto done;
    }

    /* Unfilter and convert, row by row, as far as the data goes. */
    size_t bpp = ((size_t)p->depth * p->channels + 7) / 8;
    bool fast = p->depth == 8 && (p->color_type == 2 || p->color_type == 6) && !p->has_trns;
    uint64_t rows_done = 0, rows_total = 0;
    for (int i = 0; i < pass_count; i++)
        rows_total += passes[i].height;
    for (int i = 0; i < pass_count && r == GFX_IMAGE_OK; i++) {
        const struct pass *s = &passes[i];
        uint8_t *prior = NULL;
        for (uint32_t y = 0; y < s->height; y++) {
            uint8_t *row = raw + s->offset + (size_t)y * (s->row_bytes + 1);
            if ((size_t)(row - raw) + s->row_bytes + 1 > got ||
                !unfilter(row[0], row + 1, prior, s->row_bytes, bpp)) {
                damaged = true;
                break;
            }
            if (fast)
                convert_row_rgb8(p, s, row + 1, y, out);
            else
                convert_row(p, s, row + 1, y, out);
            prior = row + 1;
            if ((++rows_done & 63) == 0 && !dec_progress(o, rows_done, rows_total)) {
                r = GFX_IMAGE_CANCELLED;
                break;
            }
        }
        if (damaged)
            break;
    }
    dec_free(raw);
    if (r == GFX_IMAGE_OK && damaged && strict)
        r = GFX_IMAGE_CORRUPT;
    if (r < 0)
        dec_output_free(o, out);
    else
        info->partial = damaged;
done:
    dec_free(p);
    return r;
}
