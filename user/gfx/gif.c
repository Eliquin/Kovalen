/*
 * gif.c - reading GIF pictures and animations. See gif.h.
 *
 * THE FILE
 *   "GIF87a" or "GIF89a", the "logical screen" (the canvas size), maybe a
 *   GLOBAL palette (up to 256 colours), then blocks:
 *     0x2C  an image (a frame): its rectangle on the canvas, maybe its
 *           own LOCAL palette, whether its rows are interlaced, and its
 *           pixels - palette indexes, LZW-compressed
 *     0x21  an extension: 0xF9 "graphic control" (the next frame's delay,
 *           its transparent colour index, its disposal), 0xFF application
 *           data ("NETSCAPE2.0" carries the loop count), comments...
 *     0x3B  the end
 *   Variable-length data is cut into SUB-BLOCKS: a length byte (1-255),
 *   the bytes, ..., and a 0 length to end.
 *
 * LZW (Lempel-Ziv-Welch) builds a dictionary of strings while decoding:
 * codes below 2^n stand for one palette index each, two special codes
 * mean "clear the dictionary" and "end", and every other code adds a new
 * string: the previous code's string plus the first index of the next.
 * Codes start n + 1 bits wide and grow to at most 12 bits as the
 * dictionary fills. The dictionary keeps each string as (prefix code,
 * last index), so a string is written backwards from its end - we know
 * its length, so it goes straight to its place.
 *
 * INTERLACED images store rows 0, 8, 16..., then 4, 12..., then 2, 6...,
 * then the odd rows - like PNG's Adam7 but rows only.
 *
 * Damage: data that ends early or codes that make no sense end the frame
 * there (the rest of it is left as it was); the picture is "partial".
 */
#include "gfx/decode.h"
#include "gfx/gif.h"
#include "lib/string.h"

#define MAX_CODES 4096

/* -------------------------------------------------------------- helpers -- */

/* Skip sub-blocks from pos: returns the position after the 0 terminator
 * (or the end of the data). */
static size_t skip_sub_blocks(const uint8_t *d, size_t n, size_t pos)
{
    while (pos < n) {
        size_t len = d[pos];
        pos++;
        if (len == 0)
            return pos;
        if (len > n - pos)
            return n;
        pos += len;
    }
    return n;
}

static void read_palette(const uint8_t *p, uint32_t count, uint32_t *out)
{
    for (uint32_t i = 0; i < count; i++, p += 3)
        out[i] = 0xFF000000u | (uint32_t)p[0] << 16 | (uint32_t)p[1] << 8 | p[2];
}

struct header {
    int32_t  width, height;
    bool     has_global;
    uint32_t global_count;
    uint8_t  color_bits;
    size_t   first;                 /* after the header and palette       */
};

static int read_header(const uint8_t *d, size_t n, struct header *h)
{
    if (n < 6 || memcmp(d, "GIF", 3) != 0)
        return GFX_IMAGE_UNKNOWN;
    if (memcmp(d + 3, "87a", 3) != 0 && memcmp(d + 3, "89a", 3) != 0)
        return GFX_IMAGE_UNKNOWN;
    if (n < 13)
        return GFX_IMAGE_TRUNCATED;
    h->width = (int32_t)dec_le16(d + 6);
    h->height = (int32_t)dec_le16(d + 8);
    uint8_t packed = d[10];
    h->has_global = packed & 0x80;
    h->color_bits = (uint8_t)((packed & 7) + 1);
    h->global_count = h->has_global ? 1u << h->color_bits : 0;
    h->first = 13 + 3 * (size_t)h->global_count;
    if (h->width == 0 || h->height == 0)
        return GFX_IMAGE_CORRUPT;
    if (h->first > n)
        return GFX_IMAGE_TRUNCATED;
    return GFX_IMAGE_OK;
}

/* One frame's description, from the block at pos (0x2C) and the graphic
 * control extension before it. */
struct frame {
    struct gfx_rect rect;
    bool     interlaced;
    bool     has_local;
    uint32_t local_count;
    size_t   palette;               /* where the local palette is         */
    size_t   data;                  /* the LZW minimum code size byte     */
    size_t   end;                   /* after the frame's sub-blocks       */
    int      disposal;
    int      transparent;           /* index, or -1                       */
    uint32_t delay_cs;              /* hundredths of a second             */
};

/*
 * Walk blocks from *pos to the next frame. Returns 1 with *f filled in
 * (*pos after the frame), 0 at the end of the file, or a negative error
 * for a broken block structure. *loops gets the NETSCAPE loop count if
 * one is passed.
 */
static int next_frame(const uint8_t *d, size_t n, size_t *pos, struct frame *f,
                      uint32_t *loops)
{
    int disposal = 0, transparent = -1;
    uint32_t delay = 0;
    while (*pos < n) {
        uint8_t kind = d[*pos];
        if (kind == 0x3B)
            return 0;
        if (kind == 0x21) {
            if (n - *pos < 2)
                return GFX_IMAGE_TRUNCATED;
            uint8_t label = d[*pos + 1];
            size_t body = *pos + 2;
            if (label == 0xF9 && body < n && d[body] >= 4 && n - body >= 5) {
                uint8_t packed = d[body + 1];
                disposal = (packed >> 2) & 7;
                delay = dec_le16(d + body + 2);
                transparent = packed & 1 ? d[body + 4] : -1;
            } else if (label == 0xFF && body < n && d[body] == 11 && n - body >= 12 &&
                       memcmp(d + body + 1, "NETSCAPE2.0", 11) == 0) {
                size_t sub = body + 12;
                if (sub + 4 <= n && d[sub] >= 3 && d[sub + 1] == 1 && loops != NULL)
                    *loops = dec_le16(d + sub + 2);
            }
            *pos = skip_sub_blocks(d, n, body);
            continue;
        }
        if (kind != 0x2C)
            return GFX_IMAGE_CORRUPT;
        if (n - *pos < 11)
            return GFX_IMAGE_TRUNCATED;
        const uint8_t *b = d + *pos + 1;
        f->rect = gfx_rect_make((int32_t)dec_le16(b), (int32_t)dec_le16(b + 2),
                                (int32_t)dec_le16(b + 4), (int32_t)dec_le16(b + 6));
        uint8_t packed = b[8];
        f->interlaced = packed & 0x40;
        f->has_local = packed & 0x80;
        f->local_count = f->has_local ? 1u << ((packed & 7) + 1) : 0;
        f->palette = *pos + 10;
        f->data = f->palette + 3 * (size_t)f->local_count;
        if (f->data >= n)
            return GFX_IMAGE_TRUNCATED;
        f->end = skip_sub_blocks(d, n, f->data + 1);
        f->disposal = disposal;
        f->transparent = transparent;
        f->delay_cs = delay;
        *pos = f->end;
        return 1;
    }
    return 0;                               /* no trailer: the end anyway */
}

/* ------------------------------------------------------------------ info -- */

int dec_gif_info(const uint8_t *d, size_t n, struct gfx_image_info *info)
{
    struct header h;
    int r = read_header(d, n, &h);
    if (r < 0)
        return r;
    memset(info, 0, sizeof *info);
    info->format = GFX_FORMAT_GIF;
    info->width = info->stored_width = h.width;
    info->height = info->stored_height = h.height;
    info->bit_depth = h.color_bits;
    info->channels = 3;
    info->orientation = 1;
    info->palette = true;
    strlcpy(info->color, "Indexed colour", sizeof info->color);
    size_t pos = h.first;
    struct frame f;
    uint32_t loops = 0;
    uint64_t duration = 0;
    while ((r = next_frame(d, n, &pos, &f, &loops)) == 1) {
        if (info->frame_count == 0) {
            info->bit_depth = f.has_local ? (uint8_t)__builtin_ctz(f.local_count) : h.color_bits;
            info->interlaced = f.interlaced;
        }
        info->frame_count++;
        if (f.transparent >= 0)
            info->has_alpha = true;
        duration += f.delay_cs < 2 ? 100 : (uint64_t)f.delay_cs * 10;
    }
    if (info->frame_count == 0)
        return r < 0 ? r : GFX_IMAGE_TRUNCATED;
    /* A frame not covering the canvas leaves transparent parts too. */
    info->loop_count = loops;
    info->duration_ms = duration > 0xFFFFFFFFu ? 0xFFFFFFFFu : (uint32_t)duration;
    if (info->frame_count == 1)
        info->duration_ms = 0;
    return GFX_IMAGE_OK;
}

/* ------------------------------------------------------------------ LZW -- */

struct lzw {
    const uint8_t *d;
    size_t   n, pos;                /* the next data byte                 */
    size_t   block_left;            /* bytes left in this sub-block       */
    bool     ended;                 /* the 0 terminator (or the end)      */
    uint32_t bits;
    int      count;
};

static int lzw_code(struct lzw *z, int size)
{
    while (z->count < size) {
        if (z->block_left == 0) {
            if (z->ended || z->pos >= z->n)
                return -1;
            z->block_left = z->d[z->pos++];
            if (z->block_left == 0) {
                z->ended = true;
                return -1;
            }
        }
        if (z->pos >= z->n)
            return -1;
        z->bits |= (uint32_t)z->d[z->pos++] << z->count;
        z->count += 8;
        z->block_left--;
    }
    int code = (int)(z->bits & ((1u << size) - 1));
    z->bits >>= size;
    z->count -= size;
    return code;
}

struct dictionary {
    uint16_t prefix[MAX_CODES];
    uint8_t  suffix[MAX_CODES];
    uint8_t  first[MAX_CODES];      /* each string's first index          */
    uint16_t length[MAX_CODES];
};

/* Decode a frame's indexes into out[0..count). Returns how many were
 * produced (count if the frame is complete). */
static size_t lzw_decode(const uint8_t *d, size_t n, size_t pos, uint8_t *out, size_t count,
                         struct dictionary *dict)
{
    if (pos >= n)
        return 0;
    int min = d[pos];
    if (min < 1 || min > 11)
        return 0;
    struct lzw z = { .d = d, .n = n, .pos = pos + 1 };
    int clear = 1 << min, end = clear + 1;
    for (int i = 0; i < clear; i++) {
        dict->prefix[i] = 0xFFFF;
        dict->suffix[i] = dict->first[i] = (uint8_t)i;
        dict->length[i] = 1;
    }
    int size = min + 1, next = clear + 2, previous = -1;
    size_t done = 0;
    while (done < count) {
        int code = lzw_code(&z, size);
        if (code < 0 || code == end)
            break;
        if (code == clear) {
            size = min + 1;
            next = clear + 2;
            previous = -1;
            continue;
        }
        int string;
        if (previous < 0) {
            if (code >= clear)
                break;                      /* must start with a plain index */
            string = code;
        } else {
            if (code > next || (code == next && next >= MAX_CODES))
                break;                      /* a code from the future */
            /* Add previous + first index of this one (for code == next,
             * the "KwKwK" case, that is previous's own first index). */
            if (next < MAX_CODES) {
                dict->prefix[next] = (uint16_t)previous;
                dict->first[next] = dict->first[previous];
                dict->suffix[next] = code == next ? dict->first[previous] : dict->first[code];
                dict->length[next] = (uint16_t)(dict->length[previous] + 1);
                next++;
                if (next == (1 << size) && size < 12)
                    size++;
            }
            string = code;
        }
        /* Write the string backwards from its end. */
        size_t len = dict->length[string];
        size_t keep = len <= count - done ? len : count - done;
        int c = string;
        for (size_t skip = len; skip > keep; skip--)
            c = dict->prefix[c];
        for (size_t i = keep; i > 0; i--) {
            out[done + i - 1] = dict->suffix[c];
            c = dict->prefix[c];
        }
        done += keep;
        previous = string;
    }
    return done;
}

/* ----------------------------------------------------------- the player -- */

/* Room for one frame's indexes (the canvas size), rounded up to 8. */
static size_t index_bytes(const struct gfx_gif *g)
{
    return ((size_t)g->width * (size_t)g->height + 7) & ~(size_t)7;
}

static void clear_rect(struct gfx_surface *s, struct gfx_rect r)
{
    r = gfx_rect_intersect(r, gfx_surface_rect(s));
    for (int32_t y = r.y; y < r.y + r.h; y++)
        memset(s->pixels + (size_t)y * s->stride + r.x, 0, (size_t)r.w * 4);
}

int gfx_gif_open(struct gfx_gif *g, const void *data, size_t size,
                 const struct gfx_decode_options *options)
{
    memset(g, 0, sizeof *g);
    struct header h;
    int r = read_header(data, size, &h);
    if (r < 0)
        return r;
    if (!dec_size_ok(options, h.width, h.height))
        return GFX_IMAGE_TOO_LARGE;
    g->data = data;
    g->size = size;
    g->width = h.width;
    g->height = h.height;
    g->first = g->pos = h.first;
    g->options = options;
    g->global_count = h.global_count;
    read_palette(g->data + 13, h.global_count, g->global);
    /* Count the frames (and find the loop count) first. */
    size_t pos = h.first;
    struct frame f;
    bool restores = false;
    while ((r = next_frame(g->data, size, &pos, &f, &g->loop_count)) == 1) {
        g->frame_count++;
        restores |= f.disposal == 3;
    }
    if (g->frame_count == 0)
        return r < 0 ? r : GFX_IMAGE_TRUNCATED;
    /* The memory it will take, before any of it is allocated: the
     * canvas, one frame's indexes and the dictionary, and a copy of the
     * canvas if a frame asks for what was under it back (disposal 3). */
    uint64_t canvas = (uint64_t)h.width * (uint64_t)h.height;
    if (!dec_memory_ok(options, sizeof *g + canvas * 4 + index_bytes(g) +
                                sizeof(struct dictionary) + (restores ? canvas * 4 : 0)))
        return GFX_IMAGE_TOO_LARGE;
    r = dec_output(options, h.width, h.height, &g->canvas);
    if (r < 0)
        return r;
    /* The indexes, then (aligned) the LZW dictionary. */
    g->indexes = dec_alloc(index_bytes(g) + sizeof(struct dictionary));
    if (g->indexes == NULL) {
        gfx_gif_close(g);
        return GFX_IMAGE_NO_MEMORY;
    }
    g->frame = g->frame_count;          /* "before the first" */
    return GFX_IMAGE_OK;
}

void gfx_gif_rewind(struct gfx_gif *g)
{
    if (g->canvas.pixels != NULL)
        clear_rect(&g->canvas, gfx_surface_rect(&g->canvas));
    g->pos = g->first;
    g->frame = g->frame_count;
    g->last_disposal = 0;
}

/* Put the decoded indexes of frame f (its own size) onto the canvas. */
static void draw_frame(struct gfx_gif *g, const struct frame *f, const uint32_t *palette,
                       uint32_t palette_count, size_t produced)
{
    struct gfx_surface *s = &g->canvas;
    int32_t fw = f->rect.w, fh = f->rect.h;
    /* Interlaced row order: the passes' first rows and steps. */
    static const uint8_t pass_start[4] = { 0, 4, 2, 1 }, pass_step[4] = { 8, 8, 4, 2 };
    int pass = 0;
    int32_t row = 0;
    for (int32_t i = 0; i < fh; i++) {
        if ((size_t)i * (size_t)fw >= produced)
            break;
        int32_t y;
        if (f->interlaced) {
            while (pass < 4 && row >= fh) {
                pass++;
                row = pass < 4 ? pass_start[pass] : fh;
            }
            if (pass >= 4)
                break;
            y = row;
            row += pass_step[pass];
        } else {
            y = i;
        }
        int32_t cy = f->rect.y + y;
        if (cy < 0 || cy >= s->height)
            continue;
        const uint8_t *src = g->indexes + (size_t)i * (size_t)fw;
        size_t avail = produced - (size_t)i * (size_t)fw;
        uint32_t *dst = s->pixels + (size_t)cy * s->stride;
        for (int32_t x = 0; x < fw && (size_t)x < avail; x++) {
            int32_t cx = f->rect.x + x;
            if (cx >= s->width)
                break;
            uint8_t index = src[x];
            if ((int)index == f->transparent)
                continue;
            dst[cx] = index < palette_count ? palette[index] : 0xFF000000u;
        }
    }
}

int gfx_gif_next(struct gfx_gif *g, uint32_t *delay_ms)
{
    if (g->canvas.pixels == NULL)
        return GFX_IMAGE_CORRUPT;
    int wrapped = 0;
    if (g->frame + 1 >= g->frame_count) {
        /* Past the last frame: round again ("before the first" isn't a
         * round: that is the very first frame). */
        wrapped = g->frame < g->frame_count;
        gfx_gif_rewind(g);
    }
    /* What the previous frame asked to happen to its rectangle. */
    if (g->last_disposal == 2) {
        clear_rect(&g->canvas, g->last);
    } else if (g->last_disposal == 3 && g->saved != NULL) {
        /* Only what the frame drew on was saved, and changed. */
        struct gfx_rect r = gfx_rect_intersect(g->saved_rect, gfx_surface_rect(&g->canvas));
        for (int32_t y = r.y; y < r.y + r.h; y++)
            memcpy(g->canvas.pixels + (size_t)y * g->canvas.stride + r.x,
                   g->saved + (size_t)y * (size_t)g->width + r.x, (size_t)r.w * 4);
    }
    struct frame f;
    int r = next_frame(g->data, g->size, &g->pos, &f, NULL);
    if (r != 1) {
        /* The file ended earlier than counted (it can't, but be safe). */
        g->partial = true;
        g->frame = g->frame_count - 1;
        g->last_disposal = 0;
        if (delay_ms != NULL)
            *delay_ms = 100;
        return wrapped;
    }
    g->frame = g->frame == g->frame_count ? 0 : g->frame + 1;
    /* Decode within the canvas's budget (a frame may claim to be bigger
     * than the canvas: only what lands on it is decoded). */
    uint32_t local[256];
    const uint32_t *palette = g->global;
    uint32_t palette_count = g->global_count;
    if (f.has_local) {
        read_palette(g->data + f.palette, f.local_count, local);
        palette = local;
        palette_count = f.local_count;
    }
    size_t pixels = (size_t)f.rect.w * (size_t)f.rect.h;
    size_t budget = (size_t)g->width * (size_t)g->height;
    struct gfx_rect visible = gfx_rect_intersect(f.rect, gfx_surface_rect(&g->canvas));
    g->saved_rect = gfx_rect_make(0, 0, 0, 0);
    if (pixels > 0 && !gfx_rect_empty(visible)) {
        /* Rows in file order: those below the canvas never show, so a
         * frame that is mostly below it costs only its visible rows
         * (audit 15, r2 F8). Interlaced rows come in four passes, any of
         * which may land on the canvas: those are decoded whole. */
        size_t rows = (size_t)f.rect.h;
        if (!f.interlaced && f.rect.y + f.rect.h > g->height)
            rows = (size_t)(g->height - f.rect.y);
        if (rows * (size_t)f.rect.w < pixels)
            pixels = rows * (size_t)f.rect.w;
        if (pixels > budget) {
            /* Only frames that fit the canvas are decoded whole; a
             * bigger one is cut to its first rows that fit. */
            f.rect.h = (int32_t)(budget / (size_t)f.rect.w);
            pixels = (size_t)f.rect.w * (size_t)f.rect.h;
            g->partial = true;
        }
        struct dictionary *dict = (struct dictionary *)(void *)(g->indexes + index_bytes(g));
        size_t produced = lzw_decode(g->data, g->size, f.data, g->indexes, pixels, dict);
        if (produced < pixels)
            g->partial = true;
        if (f.disposal == 3) {
            /* Keep what is under the part the frame draws on: the rows its
             * data reached (all its rows when interlaced), clipped to the
             * canvas - never the whole canvas for a small or empty frame. */
            struct gfx_rect drawn = f.rect;
            if (!f.interlaced)
                drawn.h = (int32_t)((produced + (size_t)f.rect.w - 1) / (size_t)f.rect.w);
            drawn = gfx_rect_intersect(drawn, gfx_surface_rect(&g->canvas));
            if (g->saved == NULL && !gfx_rect_empty(drawn))
                g->saved = dec_alloc((size_t)g->width * (size_t)g->height * 4);
            if (g->saved != NULL && !gfx_rect_empty(drawn)) {
                for (int32_t y = drawn.y; y < drawn.y + drawn.h; y++)
                    memcpy(g->saved + (size_t)y * (size_t)g->width + drawn.x,
                           g->canvas.pixels + (size_t)y * g->canvas.stride + drawn.x,
                           (size_t)drawn.w * 4);
                g->saved_rect = drawn;
            }
        }
        draw_frame(g, &f, palette, palette_count, produced);
    }
    g->last = f.rect;
    g->last_disposal = f.disposal;
    if (delay_ms != NULL)
        *delay_ms = f.delay_cs < 2 ? 100 : f.delay_cs * 10;
    return wrapped;
}

void gfx_gif_close(struct gfx_gif *g)
{
    if (g->canvas.pixels != NULL)
        dec_output_free(g->options, &g->canvas);
    dec_free(g->indexes);
    dec_free(g->saved);
    memset(g, 0, sizeof *g);
}

/* --------------------------------------------------- the first frame -- */

int dec_gif_decode(const uint8_t *d, size_t n, const struct gfx_decode_options *o,
                   struct gfx_surface *out, struct gfx_image_info *info)
{
    int r = dec_gif_info(d, n, info);
    if (r < 0)
        return r;
    struct gfx_gif *g = dec_alloc(sizeof *g);
    if (g == NULL)
        return GFX_IMAGE_NO_MEMORY;
    r = gfx_gif_open(g, d, n, o);
    if (r == GFX_IMAGE_OK) {
        uint32_t delay;
        r = gfx_gif_next(g, &delay);
        if (r >= 0) {
            r = GFX_IMAGE_OK;
            if (g->partial && o != NULL && o->strict) {
                r = GFX_IMAGE_CORRUPT;
            } else {
                info->partial = g->partial;
                *out = g->canvas;               /* the canvas becomes the picture */
                memset(&g->canvas, 0, sizeof g->canvas);
            }
        }
        gfx_gif_close(g);
    }
    dec_free(g);
    return r;
}
