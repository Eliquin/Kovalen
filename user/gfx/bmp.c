/*
 * bmp.c - the BMP reader and writer. See bmp.h.
 *
 * THE FILE LAYOUT (all numbers little-endian)
 *
 *   offset 0   "BM", file size, 4 reserved bytes, OFFSET of the pixels
 *   offset 14  the DIB header: its own size first (which tells its
 *              version), then width, height, bits per pixel, compression...
 *              (newer versions only add fields at the end)
 *   then       colour masks (only with a 40-byte header + BI_BITFIELDS)
 *   then       the palette (only for 1/4/8 bits per pixel)
 *   OFFSET     the pixels: rows of `stride` bytes (each row padded to a
 *              multiple of 4), the BOTTOM row first - unless the height
 *              is negative, which means top row first.
 *
 * The reader first PARSES everything into a `struct layout`, checking
 * every field and every size against the data really present. Decoding
 * then only follows the layout, with nothing left to go wrong - except in
 * RLE-compressed data, which is checked step by step as it is unpacked.
 */
#include "gfx/bmp.h"
#include "gfx/pixel.h"

/* Compression values. */
#define BI_RGB            0
#define BI_RLE8           1
#define BI_RLE4           2
#define BI_BITFIELDS      3
#define BI_JPEG           4
#define BI_PNG            5
#define BI_ALPHABITFIELDS 6

#define FILE_HEADER 14
#define INFO_HEADER 40
#define V4_HEADER   108

const char *gfx_bmp_error_name(int error)
{
    switch (error) {
    case GFX_BMP_OK:          return "no error";
    case GFX_BMP_NOT_BMP:     return "not a BMP image";
    case GFX_BMP_TRUNCATED:   return "image file is cut off";
    case GFX_BMP_UNSUPPORTED: return "unsupported kind of BMP";
    case GFX_BMP_TOO_LARGE:   return "image is too large";
    case GFX_BMP_CORRUPT:     return "image file is damaged";
    case GFX_BMP_NO_ROOM:     return "not enough room for the image";
    default:                  return "unknown image error";
    }
}

/* Little-endian reads; callers have checked the bytes exist. */
static inline uint16_t u16_at(const uint8_t *d, size_t at)
{
    return (uint16_t)(d[at] | d[at + 1] << 8);
}

static inline uint32_t u32_at(const uint8_t *d, size_t at)
{
    return (uint32_t)d[at] | (uint32_t)d[at + 1] << 8 | (uint32_t)d[at + 2] << 16 |
           (uint32_t)d[at + 3] << 24;
}

/* One colour channel inside a 16- or 32-bit pixel: which bits, and how to
 * stretch them to 0-255 (a 5-bit channel's 31 must become 255). */
struct channel {
    uint32_t mask;
    uint32_t shift;         /* position of the lowest bit */
    uint32_t bits;          /* how many bits              */
};

struct layout {
    struct gfx_bmp_info info;
    const uint8_t *data;
    size_t size;
    size_t pixels;          /* offset of the pixel data                 */
    uint64_t stride;        /* bytes per stored row (uncompressed)      */
    struct channel red, green, blue, alpha;     /* 16/32 bits           */
    uint32_t palette[256];  /* premultiplied (all opaque)               */
    uint32_t palette_count;
};

/* Fill in a channel from its mask; false if the bits aren't contiguous
 * (legal in theory, never seen in practice - refused rather than guessed). */
static bool make_channel(struct channel *c, uint32_t mask)
{
    c->mask = mask;
    c->shift = 0;
    c->bits = 0;
    if (mask == 0)
        return true;
    while (!(mask & 1)) {
        mask >>= 1;
        c->shift++;
    }
    while (mask & 1) {
        mask >>= 1;
        c->bits++;
    }
    return mask == 0;
}

/* A channel's value in 0-255 (`missing` if the mask is empty). */
static inline uint32_t channel_value(const struct channel *c, uint32_t pixel, uint32_t missing)
{
    if (c->bits == 0)
        return missing;
    uint32_t v = (pixel & c->mask) >> c->shift;
    if (c->bits >= 8)
        return v >> (c->bits - 8);
    return v * 255 / ((1u << c->bits) - 1);
}

/* Read a 16- or 32-bit pixel's value at p. */
static inline uint32_t packed_at(const uint8_t *p, uint32_t bits)
{
    return bits == 16 ? u16_at(p, 0) : u32_at(p, 0);
}

static int parse(const void *data, size_t size, struct layout *l)
{
    const uint8_t *d = data;
    l->data = d;
    l->size = size;
    if (size < 2 || d[0] != 'B' || d[1] != 'M')
        return GFX_BMP_NOT_BMP;
    if (size < FILE_HEADER + 4)
        return GFX_BMP_TRUNCATED;
    uint32_t pixel_offset = u32_at(d, 10);
    uint32_t header = u32_at(d, 14);

    /* Which header? */
    bool core = header == 12;
    if (header == 16 || header == 64)
        return GFX_BMP_UNSUPPORTED;             /* OS/2 2.x */
    if (!core && header != 40 && header != 52 && header != 56 && header < V4_HEADER)
        return GFX_BMP_CORRUPT;
    if (header > 4096)
        return GFX_BMP_CORRUPT;                 /* no real header is this big */
    if ((uint64_t)FILE_HEADER + header > size)
        return GFX_BMP_TRUNCATED;

    int64_t width, height;
    uint32_t planes, bits, compression = BI_RGB, colors_used = 0;
    if (core) {
        width = u16_at(d, 18);
        height = u16_at(d, 20);
        planes = u16_at(d, 22);
        bits = u16_at(d, 24);
    } else {
        width = (int32_t)u32_at(d, 18);
        height = (int32_t)u32_at(d, 22);
        planes = u16_at(d, 26);
        bits = u16_at(d, 28);
        compression = u32_at(d, 30);
        colors_used = u32_at(d, 46);
    }
    if (planes != 1 || width <= 0 || height == 0)
        return GFX_BMP_CORRUPT;
    l->info.top_down = height < 0;
    if (height < 0)
        height = -height;                       /* int64: -INT32_MIN is fine */
    if (width > GFX_BMP_MAX_SIDE || height > GFX_BMP_MAX_SIDE ||
        (uint64_t)width * (uint64_t)height > GFX_BMP_MAX_PIXELS)
        return GFX_BMP_TOO_LARGE;
    l->info.width = (int32_t)width;
    l->info.height = (int32_t)height;
    l->info.bits_per_pixel = (uint16_t)bits;
    l->info.compression = compression;

    /* Bits per pixel and compression must go together. */
    if (bits != 1 && bits != 4 && bits != 8 && bits != 16 && bits != 24 && bits != 32)
        return GFX_BMP_CORRUPT;
    switch (compression) {
    case BI_RGB:
        break;
    case BI_RLE8:
    case BI_RLE4:
        if (bits != (compression == BI_RLE8 ? 8u : 4u))
            return GFX_BMP_CORRUPT;
        if (l->info.top_down)
            return GFX_BMP_CORRUPT;             /* the format forbids it */
        break;
    case BI_BITFIELDS:
    case BI_ALPHABITFIELDS:
        if (bits != 16 && bits != 32)
            return GFX_BMP_CORRUPT;
        break;
    case BI_JPEG:
    case BI_PNG:
        return GFX_BMP_UNSUPPORTED;
    default:
        return GFX_BMP_UNSUPPORTED;
    }

    /* Colour masks. */
    size_t after_header = FILE_HEADER + header;
    uint32_t masks[4] = { 0, 0, 0, 0 };
    if (compression == BI_BITFIELDS || compression == BI_ALPHABITFIELDS) {
        size_t count = compression == BI_ALPHABITFIELDS ? 4 : 3;
        size_t at = FILE_HEADER + INFO_HEADER;
        if (header == INFO_HEADER) {
            /* Old style: the masks follow the header. */
            if (after_header + count * 4 > size)
                return GFX_BMP_TRUNCATED;
            after_header += count * 4;
        } else if (header < 56) {
            count = 3;                          /* the 52-byte header has no alpha */
        } else {
            count = 4;                          /* 56 and up include alpha */
        }
        for (size_t i = 0; i < count; i++)
            masks[i] = u32_at(d, at + 4 * i);
    } else if (bits == 16) {
        masks[0] = 0x7C00;                      /* the default: 5-5-5 */
        masks[1] = 0x03E0;
        masks[2] = 0x001F;
    } else if (bits == 32) {
        masks[0] = 0x00FF0000;                  /* the default: 8-8-8, no alpha */
        masks[1] = 0x0000FF00;
        masks[2] = 0x000000FF;
    }
    if (bits == 16)
        for (int i = 0; i < 4; i++)
            if (masks[i] > 0xFFFF)
                return GFX_BMP_CORRUPT;
    if ((masks[0] & masks[1]) || (masks[0] & masks[2]) || (masks[1] & masks[2]) ||
        (masks[3] & (masks[0] | masks[1] | masks[2])))
        return GFX_BMP_CORRUPT;                 /* channels overlapping */
    if (!make_channel(&l->red, masks[0]) || !make_channel(&l->green, masks[1]) ||
        !make_channel(&l->blue, masks[2]) || !make_channel(&l->alpha, masks[3]))
        return GFX_BMP_UNSUPPORTED;

    /* The palette: B, G, R (and one unused byte, except in core files). */
    l->palette_count = 0;
    if (bits <= 8) {
        uint32_t most = 1u << bits;
        uint32_t count = colors_used == 0 || colors_used > most ? most : colors_used;
        size_t entry = core ? 3 : 4;
        uint64_t end = (uint64_t)after_header + (uint64_t)count * entry;
        if (end > size)
            return GFX_BMP_TRUNCATED;
        for (uint32_t i = 0; i < count; i++) {
            const uint8_t *e = d + after_header + (size_t)i * entry;
            l->palette[i] = 0xFF000000u | (uint32_t)e[2] << 16 | (uint32_t)e[1] << 8 | e[0];
        }
        /* Pixels pointing past the palette show black. */
        for (uint32_t i = count; i < 256; i++)
            l->palette[i] = 0xFF000000u;
        l->palette_count = count;
        after_header = (size_t)end;
    }

    /* The pixels: after the headers and palette, and all present. */
    if (pixel_offset > size)
        return GFX_BMP_TRUNCATED;
    if (pixel_offset < after_header)
        return GFX_BMP_CORRUPT;                 /* pixels inside the headers */
    l->pixels = pixel_offset;
    l->stride = (((uint64_t)width * bits + 31) / 32) * 4;
    bool compressed = compression == BI_RLE8 || compression == BI_RLE4;
    if (!compressed) {
        /* The last row's padding may be missing: some writers skip it. */
        uint64_t last_row = ((uint64_t)width * bits + 7) / 8;
        uint64_t needed = l->stride * (uint64_t)(height - 1) + last_row;
        if (needed > size - pixel_offset)
            return GFX_BMP_TRUNCATED;
    }

    /* Transparency. Some programs write an alpha mask but leave every
     * alpha at 0, meaning "not used": such an image would come out
     * completely invisible, so if no pixel has any alpha, ignore it. */
    l->info.has_alpha = compressed;
    if (l->alpha.bits > 0) {
        bool any = false;
        uint32_t step = bits / 8;
        for (int64_t row = 0; row < height && !any; row++) {
            const uint8_t *p = d + pixel_offset + (size_t)(row * (int64_t)l->stride);
            for (int64_t x = 0; x < width; x++, p += step)
                if (packed_at(p, bits) & l->alpha.mask) {
                    any = true;
                    break;
                }
        }
        if (any)
            l->info.has_alpha = true;
        else
            make_channel(&l->alpha, 0);
    }
    return GFX_BMP_OK;
}

int gfx_bmp_info(const void *data, size_t size, struct gfx_bmp_info *info)
{
    struct layout l;            /* about 1 KB: fine on the stack */
    if (data == NULL || info == NULL)
        return GFX_BMP_NOT_BMP;
    int result = parse(data, size, &l);
    if (result == GFX_BMP_OK)
        *info = l.info;
    return result;
}

/* ---------------------------------------------------------- decoding -- */

static inline uint32_t *out_row(const struct gfx_surface *s, int32_t y)
{
    return s->pixels + (size_t)y * (size_t)s->stride;
}

static void decode_plain(const struct layout *l, struct gfx_surface *out)
{
    int32_t width = l->info.width, height = l->info.height;
    uint32_t bits = l->info.bits_per_pixel;
    for (int32_t row = 0; row < height; row++) {
        const uint8_t *src = l->data + l->pixels + (size_t)row * (size_t)l->stride;
        uint32_t *dst = out_row(out, l->info.top_down ? row : height - 1 - row);
        switch (bits) {
        case 1:
        case 4:
        case 8: {
            /* Several pixels per byte, the leftmost in the highest bits. */
            uint32_t per_byte = 8 / bits, mask = (1u << bits) - 1;
            for (int32_t x = 0; x < width; x++) {
                uint32_t byte = src[x / per_byte];
                uint32_t shift = (per_byte - 1 - (uint32_t)x % per_byte) * bits;
                dst[x] = l->palette[(byte >> shift) & mask];
            }
            break;
        }
        case 24:
            for (int32_t x = 0; x < width; x++, src += 3)
                dst[x] = 0xFF000000u | (uint32_t)src[2] << 16 | (uint32_t)src[1] << 8 | src[0];
            break;
        default: {          /* 16 or 32 with masks */
            uint32_t step = bits / 8;
            for (int32_t x = 0; x < width; x++, src += step) {
                uint32_t v = packed_at(src, bits);
                uint32_t straight = channel_value(&l->alpha, v, 255) << 24 |
                                    channel_value(&l->red, v, 0) << 16 |
                                    channel_value(&l->green, v, 0) << 8 |
                                    channel_value(&l->blue, v, 0);
                dst[x] = px_premultiply(straight);
            }
            break;
        }
        }
    }
}

/*
 * RLE ("run-length encoding"): instead of every pixel, pairs of bytes.
 *   n, colour    n pixels of that colour (RLE4: two colours alternating)
 *   0, 0         end of the row
 *   0, 1         end of the image
 *   0, 2, dx, dy skip right dx and up dy (skipped pixels stay transparent)
 *   0, n, ...    n pixels given one by one ("absolute"), padded to 2 bytes
 * Rows go bottom-up. Anything pointing outside the image is dropped;
 * every read is checked against the end of the data.
 */
static int decode_rle(const struct layout *l, struct gfx_surface *out)
{
    int32_t width = l->info.width, height = l->info.height;
    bool four = l->info.compression == BI_RLE4;
    for (int32_t y = 0; y < height; y++) {
        uint32_t *dst = out_row(out, y);
        for (int32_t x = 0; x < width; x++)
            dst[x] = 0;                         /* transparent until drawn */
    }
    const uint8_t *d = l->data;
    size_t at = l->pixels, end = l->size;
    int64_t x = 0, row = 0;
    /* Each step consumes at least 2 bytes, so this always ends. */
    while (row < height) {
        if (end - at < 2)
            return GFX_BMP_OK;      /* no end marker: keep what we have */
        uint32_t count = d[at], value = d[at + 1];
        at += 2;
        if (count > 0) {
            /* A run. */
            uint32_t *dst = out_row(out, height - 1 - (int32_t)row);
            for (uint32_t i = 0; i < count; i++, x++) {
                if (x >= width)
                    continue;
                uint32_t index = four ? (i & 1 ? value & 0x0F : value >> 4) : value;
                dst[x] = l->palette[index];
            }
            continue;
        }
        if (value == 0) {                       /* end of row */
            x = 0;
            row++;
        } else if (value == 1) {                /* end of image */
            break;
        } else if (value == 2) {                /* skip */
            if (end - at < 2)
                return GFX_BMP_TRUNCATED;
            x += d[at];
            row += d[at + 1];
            at += 2;
        } else {                                /* absolute pixels */
            size_t bytes = four ? (value + 1) / 2 : value;
            size_t padded = (bytes + 1) & ~(size_t)1;
            if (end - at < bytes)
                return GFX_BMP_TRUNCATED;
            uint32_t *dst = out_row(out, height - 1 - (int32_t)row);
            for (uint32_t i = 0; i < value; i++, x++) {
                if (x >= width)
                    continue;
                uint8_t byte = d[at + (four ? i / 2 : i)];
                uint32_t index = four ? (i & 1 ? byte & 0x0F : byte >> 4) : byte;
                dst[x] = l->palette[index];
            }
            at += end - at < padded ? end - at : padded;
        }
    }
    return GFX_BMP_OK;
}

int gfx_bmp_decode(const void *data, size_t size, struct gfx_surface *out)
{
    struct layout l;
    if (data == NULL || out == NULL || out->pixels == NULL)
        return GFX_BMP_NO_ROOM;
    int result = parse(data, size, &l);
    if (result != GFX_BMP_OK)
        return result;
    if (out->width < l.info.width || out->height < l.info.height)
        return GFX_BMP_NO_ROOM;
    if (l.info.compression == BI_RLE8 || l.info.compression == BI_RLE4)
        return decode_rle(&l, out);
    decode_plain(&l, out);
    return GFX_BMP_OK;
}

/* ---------------------------------------------------------- encoding -- */

static inline void put16(uint8_t *d, size_t at, uint32_t v)
{
    d[at] = (uint8_t)v;
    d[at + 1] = (uint8_t)(v >> 8);
}

static inline void put32(uint8_t *d, size_t at, uint32_t v)
{
    d[at] = (uint8_t)v;
    d[at + 1] = (uint8_t)(v >> 8);
    d[at + 2] = (uint8_t)(v >> 16);
    d[at + 3] = (uint8_t)(v >> 24);
}

static uint64_t encoded_stride(int32_t width, bool alpha)
{
    return alpha ? (uint64_t)width * 4 : ((uint64_t)width * 3 + 3) & ~(uint64_t)3;
}

size_t gfx_bmp_encoded_size(int32_t width, int32_t height, bool alpha)
{
    if (width <= 0 || height <= 0 || width > GFX_BMP_MAX_SIDE || height > GFX_BMP_MAX_SIDE)
        return 0;
    uint64_t total = FILE_HEADER + (alpha ? V4_HEADER : INFO_HEADER) +
                     encoded_stride(width, alpha) * (uint64_t)height;
    return total > 0xFFFFFFFFu ? 0 : (size_t)total;
}

int64_t gfx_bmp_encode(const struct gfx_surface *s, struct gfx_rect r, bool alpha,
                       void *out, size_t out_size)
{
    if (s == NULL || s->pixels == NULL || out == NULL)
        return GFX_BMP_NO_ROOM;
    r = gfx_rect_intersect(r, gfx_surface_rect(s));
    size_t total = gfx_bmp_encoded_size(r.w, r.h, alpha);
    if (gfx_rect_empty(r) || total == 0)
        return GFX_BMP_TOO_LARGE;
    if (out_size < total)
        return GFX_BMP_NO_ROOM;
    uint8_t *d = out;
    uint32_t header = alpha ? V4_HEADER : INFO_HEADER;
    uint32_t offset = FILE_HEADER + header;
    uint64_t stride = encoded_stride(r.w, alpha);

    for (uint32_t i = 0; i < offset; i++)
        d[i] = 0;
    d[0] = 'B';
    d[1] = 'M';
    put32(d, 2, (uint32_t)total);
    put32(d, 10, offset);
    put32(d, 14, header);
    put32(d, 18, (uint32_t)r.w);
    put32(d, 22, (uint32_t)r.h);                /* positive: bottom row first */
    put16(d, 26, 1);                            /* planes */
    put16(d, 28, alpha ? 32 : 24);
    put32(d, 30, alpha ? BI_BITFIELDS : BI_RGB);
    put32(d, 34, (uint32_t)(stride * (uint64_t)r.h));
    put32(d, 38, 2835);                         /* 72 dots per inch, in   */
    put32(d, 42, 2835);                         /* dots per metre         */
    if (alpha) {
        put32(d, 54, 0x00FF0000);               /* red, green, blue, alpha masks */
        put32(d, 58, 0x0000FF00);
        put32(d, 62, 0x000000FF);
        put32(d, 66, 0xFF000000);
        put32(d, 70, 0x73524742);               /* colour space "sRGB" */
    }

    for (int32_t i = 0; i < r.h; i++) {
        const uint32_t *src = s->pixels + (size_t)(r.y + r.h - 1 - i) * (size_t)s->stride +
                              (size_t)r.x;
        uint8_t *dst = d + offset + (size_t)i * (size_t)stride;
        uint8_t *row_end = dst + stride;
        for (int32_t x = 0; x < r.w; x++) {
            uint32_t c = gfx_unpremultiply(src[x]);
            *dst++ = (uint8_t)c;
            *dst++ = (uint8_t)(c >> 8);
            *dst++ = (uint8_t)(c >> 16);
            if (alpha)
                *dst++ = (uint8_t)(c >> 24);
        }
        while (dst < row_end)
            *dst++ = 0;                         /* row padding */
    }
    return (int64_t)total;
}
