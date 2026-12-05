/*
 * synth.c - big test pictures, made on the spot, for the speed tests.
 *
 * Measuring how fast a 12-megapixel JPEG decodes needs a 12-megapixel
 * JPEG, and committing one (megabytes) is not an option. So the test
 * paints a photo-like picture (sky gradient, soft shapes, a little
 * sensor noise) and encodes it itself:
 *
 *   synth_jpeg  a baseline JPEG, 4:2:0 like most cameras: an integer
 *               forward DCT, a mild quantization table and Huffman codes
 *               built here (any valid code works: our decoder reads the
 *               tables from the file, as every decoder does);
 *   synth_png   a PNG with the Sub filter and real DEFLATE compression
 *               (fixed Huffman codes, LZ77 matches found with a hash) -
 *               so inflate, unfiltering and conversion all get measured.
 *
 * Neither aims to be a good encoder: only a valid one whose files are
 * typical work for the decoders.
 */
#include "selftest.h"
#include "gfx/inflate.h"

/* --------------------------------------------------------- the picture -- */

void synth_photo(struct gfx_surface *s, uint32_t seed)
{
    uint32_t r = seed | 1;
    int32_t w = s->width, h = s->height;
    /* A few soft discs (centre, radius, colour). */
    struct { int32_t x, y, rad; uint32_t c; } disc[12];
    for (int i = 0; i < 12; i++) {
        r ^= r << 13; r ^= r >> 17; r ^= r << 5;
        disc[i].x = (int32_t)(r % (uint32_t)w);
        r ^= r << 13; r ^= r >> 17; r ^= r << 5;
        disc[i].y = (int32_t)(r % (uint32_t)h);
        disc[i].rad = w / 20 + (int32_t)(r >> 24) * w / 2000;
        disc[i].c = r;
    }
    for (int32_t y = 0; y < h; y++) {
        uint32_t *row = s->pixels + (size_t)y * s->stride;
        int32_t sky_r = 60 + 120 * y / h, sky_g = 120 + 60 * y / h, sky_b = 230 - 90 * y / h;
        for (int32_t x = 0; x < w; x++) {
            int32_t cr = sky_r, cg = sky_g, cb = sky_b;
            for (int i = 0; i < 12; i++) {
                int32_t dx = x - disc[i].x, dy = y - disc[i].y;
                if (dx > disc[i].rad || dx < -disc[i].rad || dy > disc[i].rad || dy < -disc[i].rad)
                    continue;
                if (dx * dx + dy * dy < disc[i].rad * disc[i].rad) {
                    cr = (cr + (int32_t)(disc[i].c >> 16 & 0xFF)) / 2;
                    cg = (cg + (int32_t)(disc[i].c >> 8 & 0xFF)) / 2;
                    cb = (cb + (int32_t)(disc[i].c & 0xFF)) / 2;
                }
            }
            r ^= r << 13; r ^= r >> 17; r ^= r << 5;
            int32_t n = (int32_t)(r & 15) - 8;
            cr += n; cg += n; cb += n;
            cr = cr < 0 ? 0 : cr > 255 ? 255 : cr;
            cg = cg < 0 ? 0 : cg > 255 ? 255 : cg;
            cb = cb < 0 ? 0 : cb > 255 ? 255 : cb;
            row[x] = 0xFF000000u | (uint32_t)cr << 16 | (uint32_t)cg << 8 | (uint32_t)cb;
        }
    }
}

/* -------------------------------------------------------------- JPEG -- */

static const uint8_t zigzag[64] = {
    0, 1, 8, 16, 9, 2, 3, 10, 17, 24, 32, 25, 18, 11, 4, 5,
    12, 19, 26, 33, 40, 48, 41, 34, 27, 20, 13, 6, 7, 14, 21, 28,
    35, 42, 49, 56, 57, 50, 43, 36, 29, 22, 15, 23, 30, 37, 44, 51,
    58, 59, 52, 45, 38, 31, 39, 46, 53, 60, 61, 54, 47, 55, 62, 63,
};

struct writer {
    uint8_t *out;
    size_t   size, at;
    uint32_t bits;
    int      count;
    bool     full;
};

static void put_byte(struct writer *w, uint8_t b)
{
    if (w->at < w->size)
        w->out[w->at++] = b;
    else
        w->full = true;
}

static void put16(struct writer *w, uint32_t v)
{
    put_byte(w, (uint8_t)(v >> 8));
    put_byte(w, (uint8_t)v);
}

/* MSB-first bits, with a 0 after every 0xFF byte (JPEG "stuffing"). */
static void put_bits(struct writer *w, uint32_t value, int n)
{
    w->bits = (w->bits << n) | (value & ((1u << n) - 1));
    w->count += n;
    while (w->count >= 8) {
        uint8_t b = (uint8_t)(w->bits >> (w->count - 8));
        put_byte(w, b);
        if (b == 0xFF)
            put_byte(w, 0);
        w->count -= 8;
    }
}

/* Huffman codes: lengths chosen by hand (short for the common symbols),
 * codes assigned the canonical way. */
struct code_table {
    uint8_t  counts[16];            /* codes of length 1..16                */
    uint8_t  symbols[256];
    int      n;
    uint16_t code[256];
    uint8_t  length[256];
};

static void table_add(struct code_table *t, uint8_t symbol, int length)
{
    t->symbols[t->n++] = symbol;
    t->counts[length - 1]++;
    t->length[symbol] = (uint8_t)length;
}

static void table_codes(struct code_table *t)
{
    uint32_t code = 0;
    int k = 0;
    for (int len = 1; len <= 16; len++) {
        for (int i = 0; i < t->counts[len - 1]; i++)
            t->code[t->symbols[k++]] = (uint16_t)code++;
        code <<= 1;
    }
}

static void make_tables(struct code_table *dc, struct code_table *ac)
{
    memset(dc, 0, sizeof *dc);
    memset(ac, 0, sizeof *ac);
    for (int s = 0; s < 12; s++)
        table_add(dc, (uint8_t)s, 4);
    static const uint8_t short3[4] = { 0x00, 0x01, 0x02, 0x03 };
    static const uint8_t short6[16] = { 0x04, 0x05, 0x06, 0x07, 0x08, 0x09, 0x0A, 0x11,
                                        0x12, 0x13, 0x21, 0x22, 0x31, 0x41, 0x51, 0xF0 };
    bool used[256] = { false };
    for (int i = 0; i < 4; i++) {
        table_add(ac, short3[i], 3);
        used[short3[i]] = true;
    }
    for (int i = 0; i < 16; i++) {
        table_add(ac, short6[i], 6);
        used[short6[i]] = true;
    }
    for (int run = 0; run < 16; run++)
        for (int size = 1; size <= 10; size++) {
            uint8_t s = (uint8_t)(run << 4 | size);
            if (!used[s])
                table_add(ac, s, 10);
        }
    table_codes(dc);
    table_codes(ac);
}

/* cos table for the forward DCT, times 4096: C(u)/2 * cos((2x+1)u pi/16). */
static int32_t dct_cos[8][8];

static void dct_init(void)
{
    for (int u = 0; u < 8; u++)
        for (int x = 0; x < 8; x++) {
            float c = gfx_cos((float)((2 * x + 1) * u) * 3.14159265f / 16.0f) / 2.0f;
            if (u == 0)
                c *= 0.70710678f;
            dct_cos[u][x] = (int32_t)(c * 4096.0f + (c < 0 ? -0.5f : 0.5f));
        }
}

static int bit_size(int32_t v)
{
    uint32_t a = (uint32_t)(v < 0 ? -v : v);
    int n = 0;
    while (a != 0) {
        n++;
        a >>= 1;
    }
    return n;
}

static void encode_block(struct writer *w, const int16_t in[64], const uint8_t q[64],
                         int32_t *last_dc, const struct code_table *dc,
                         const struct code_table *ac)
{
    /* Forward DCT, rows then columns, in integers. */
    int32_t tmp[64], f[64];
    for (int y = 0; y < 8; y++)
        for (int u = 0; u < 8; u++) {
            int32_t s = 0;
            for (int x = 0; x < 8; x++)
                s += dct_cos[u][x] * in[y * 8 + x];
            tmp[y * 8 + u] = (s + 2048) >> 12;
        }
    for (int v = 0; v < 8; v++)
        for (int u = 0; u < 8; u++) {
            int32_t s = 0;
            for (int y = 0; y < 8; y++)
                s += dct_cos[v][y] * tmp[y * 8 + u];
            f[v * 8 + u] = (s + 2048) >> 12;
        }
    int32_t zz[64];
    for (int k = 0; k < 64; k++) {
        int32_t c = f[zigzag[k]], d = q[k];
        zz[k] = c >= 0 ? (c + d / 2) / d : -((-c + d / 2) / d);
    }
    int32_t diff = zz[0] - *last_dc;
    *last_dc = zz[0];
    int size = bit_size(diff);
    put_bits(w, dc->code[size], dc->length[size]);
    if (size > 0)
        put_bits(w, (uint32_t)(diff < 0 ? diff - 1 : diff), size);
    int run = 0;
    for (int k = 1; k < 64; k++) {
        if (zz[k] == 0) {
            run++;
            continue;
        }
        while (run > 15) {
            put_bits(w, ac->code[0xF0], ac->length[0xF0]);
            run -= 16;
        }
        int s = bit_size(zz[k]);
        if (s > 10)
            s = 10;                     /* (can't happen with q >= 2) */
        uint8_t sym = (uint8_t)(run << 4 | s);
        put_bits(w, ac->code[sym], ac->length[sym]);
        put_bits(w, (uint32_t)(zz[k] < 0 ? zz[k] - 1 : zz[k]), s);
        run = 0;
    }
    if (run > 0)
        put_bits(w, ac->code[0x00], ac->length[0x00]);
}

static void put_table(struct writer *w, uint8_t id, const struct code_table *t)
{
    put_byte(w, id);
    for (int i = 0; i < 16; i++)
        put_byte(w, t->counts[i]);
    for (int i = 0; i < t->n; i++)
        put_byte(w, t->symbols[i]);
}

/* The pixel (x, y) clamped into the picture, as Y, Cb, Cr. */
static void ycc_at(const struct gfx_surface *s, int32_t x, int32_t y, int32_t out[3])
{
    if (x >= s->width) x = s->width - 1;
    if (y >= s->height) y = s->height - 1;
    uint32_t p = s->pixels[(size_t)y * s->stride + x];
    int32_t r = p >> 16 & 0xFF, g = p >> 8 & 0xFF, b = p & 0xFF;
    out[0] = (19595 * r + 38470 * g + 7471 * b + 32768) >> 16;
    out[1] = ((-11059 * r - 21709 * g + 32768 * b + 32768) >> 16) + 128;
    out[2] = ((32768 * r - 27439 * g - 5329 * b + 32768) >> 16) + 128;
}

size_t synth_jpeg(const struct gfx_surface *s, uint8_t *out, size_t out_size)
{
    struct code_table dc, ac;
    make_tables(&dc, &ac);
    dct_init();
    uint8_t q[64];
    for (int k = 0; k < 64; k++)
        q[k] = (uint8_t)(2 + k / 4);
    struct writer w = { .out = out, .size = out_size };
    put16(&w, 0xFFD8);
    put16(&w, 0xFFDB);                  /* quantization table */
    put16(&w, 67);
    put_byte(&w, 0);
    for (int k = 0; k < 64; k++)
        put_byte(&w, q[k]);
    put16(&w, 0xFFC0);                  /* baseline frame, 4:2:0 */
    put16(&w, 17);
    put_byte(&w, 8);
    put16(&w, (uint32_t)s->height);
    put16(&w, (uint32_t)s->width);
    put_byte(&w, 3);
    static const uint8_t comps[3][3] = { { 1, 0x22, 0 }, { 2, 0x11, 0 }, { 3, 0x11, 0 } };
    for (int c = 0; c < 3; c++)
        for (int i = 0; i < 3; i++)
            put_byte(&w, comps[c][i]);
    put16(&w, 0xFFC4);                  /* Huffman tables */
    put16(&w, (uint32_t)(2 + 17 + dc.n + 17 + ac.n));
    put_table(&w, 0x00, &dc);
    put_table(&w, 0x10, &ac);
    put16(&w, 0xFFDA);                  /* scan */
    put16(&w, 12);
    put_byte(&w, 3);
    for (int c = 1; c <= 3; c++) {
        put_byte(&w, (uint8_t)c);
        put_byte(&w, 0x00);
    }
    put_byte(&w, 0);
    put_byte(&w, 63);
    put_byte(&w, 0);
    int32_t last[3] = { 0, 0, 0 };
    for (int32_t my = 0; my < s->height && !w.full; my += 16) {
        for (int32_t mx = 0; mx < s->width; mx += 16) {
            int16_t yb[4][64], cb[64], cr[64];
            int32_t sum_b[64] = { 0 }, sum_r[64] = { 0 };
            for (int32_t y = 0; y < 16; y++)
                for (int32_t x = 0; x < 16; x++) {
                    int32_t ycc[3];
                    ycc_at(s, mx + x, my + y, ycc);
                    yb[(y / 8) * 2 + x / 8][(y % 8) * 8 + x % 8] = (int16_t)(ycc[0] - 128);
                    sum_b[(y / 2) * 8 + x / 2] += ycc[1];
                    sum_r[(y / 2) * 8 + x / 2] += ycc[2];
                }
            for (int i = 0; i < 64; i++) {
                cb[i] = (int16_t)((sum_b[i] + 2) / 4 - 128);
                cr[i] = (int16_t)((sum_r[i] + 2) / 4 - 128);
            }
            for (int b = 0; b < 4; b++)
                encode_block(&w, yb[b], q, &last[0], &dc, &ac);
            encode_block(&w, cb, q, &last[1], &dc, &ac);
            encode_block(&w, cr, q, &last[2], &dc, &ac);
        }
    }
    if (w.count > 0)
        put_bits(&w, 0x7F, 8 - w.count);   /* pad with 1s */
    put16(&w, 0xFFD9);
    return w.full ? 0 : w.at;
}

/* --------------------------------------------------------------- PNG -- */

struct bits_lsb {
    uint8_t *out;
    size_t   size, at;
    uint64_t bits;
    int      count;
    bool     full;
};

static void lsb_put(struct bits_lsb *b, uint32_t value, int n)
{
    b->bits |= (uint64_t)value << b->count;
    b->count += n;
    while (b->count >= 8) {
        if (b->at < b->size)
            b->out[b->at++] = (uint8_t)b->bits;
        else
            b->full = true;
        b->bits >>= 8;
        b->count -= 8;
    }
}

/* A Huffman code goes out most significant bit first. */
static void huff_put(struct bits_lsb *b, uint32_t code, int n)
{
    uint32_t r = 0;
    for (int i = 0; i < n; i++)
        r |= ((code >> i) & 1) << (n - 1 - i);
    lsb_put(b, r, n);
}

static void put_literal(struct bits_lsb *b, uint32_t sym)
{
    if (sym < 144)
        huff_put(b, 0x30 + sym, 8);
    else if (sym < 256)
        huff_put(b, 0x190 + sym - 144, 9);
    else if (sym < 280)
        huff_put(b, sym - 256, 7);
    else
        huff_put(b, 0xC0 + sym - 280, 8);
}

static const uint16_t len_base[29] = { 3, 4, 5, 6, 7, 8, 9, 10, 11, 13, 15, 17, 19, 23, 27, 31,
                                       35, 43, 51, 59, 67, 83, 99, 115, 131, 163, 195, 227, 258 };
static const uint8_t len_extra[29] = { 0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 2,
                                       3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0 };
static const uint16_t dist_base[30] = { 1, 2, 3, 4, 5, 7, 9, 13, 17, 25, 33, 49, 65, 97, 129,
                                        193, 257, 385, 513, 769, 1025, 1537, 2049, 3073, 4097,
                                        6145, 8193, 12289, 16385, 24577 };
static const uint8_t dist_extra[30] = { 0, 0, 0, 0, 1, 1, 2, 2, 3, 3, 4, 4, 5, 5, 6, 6, 7, 7,
                                        8, 8, 9, 9, 10, 10, 11, 11, 12, 12, 13, 13 };

static void put_match(struct bits_lsb *b, uint32_t length, uint32_t distance)
{
    int i = 28;
    while (len_base[i] > length)
        i--;
    put_literal(b, 257 + (uint32_t)i);
    if (len_extra[i])
        lsb_put(b, length - len_base[i], len_extra[i]);
    int d = 29;
    while (dist_base[d] > distance)
        d--;
    huff_put(b, (uint32_t)d, 5);
    if (dist_extra[d])
        lsb_put(b, distance - dist_base[d], dist_extra[d]);
}

/* One fixed-Huffman DEFLATE block of data, greedy LZ77 matching. */
static void deflate_fixed(struct bits_lsb *b, const uint8_t *data, size_t n, int32_t *head)
{
    lsb_put(b, 1, 1);                   /* the last block */
    lsb_put(b, 1, 2);                   /* fixed codes */
    for (int i = 0; i < (1 << 15); i++)
        head[i] = -1;
    size_t i = 0;
    while (i < n && !b->full) {
        if (i + 3 <= n) {
            uint32_t h = ((uint32_t)data[i] << 10 ^ (uint32_t)data[i + 1] << 5 ^ data[i + 2]) &
                         0x7FFF;
            int32_t cand = head[h];
            head[h] = (int32_t)i;
            if (cand >= 0 && i - (size_t)cand <= 32768) {
                size_t len = 0, max = n - i < 258 ? n - i : 258;
                while (len < max && data[(size_t)cand + len] == data[i + len])
                    len++;
                if (len >= 3) {
                    put_match(b, (uint32_t)len, (uint32_t)(i - (size_t)cand));
                    i += len;
                    continue;
                }
            }
        }
        put_literal(b, data[i++]);
    }
    put_literal(b, 256);
    if (b->count > 0)
        lsb_put(b, 0, 8 - b->count);
}

static void put32be(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v >> 24);
    p[1] = (uint8_t)(v >> 16);
    p[2] = (uint8_t)(v >> 8);
    p[3] = (uint8_t)v;
}

/* Append a chunk (its data already at out + at + 8). */
static size_t finish_chunk(uint8_t *out, size_t at, const char *type, size_t length)
{
    put32be(out + at, (uint32_t)length);
    memcpy(out + at + 4, type, 4);
    put32be(out + at + 8 + length, gfx_crc32(0, out + at + 4, length + 4));
    return at + 12 + length;
}

size_t synth_png(const struct gfx_surface *s, uint8_t *out, size_t out_size)
{
    size_t row = 1 + (size_t)s->width * 3, raw_size = row * (size_t)s->height;
    uint8_t *raw = memory_map(raw_size, NULL);
    int32_t *head = malloc((1 << 15) * sizeof *head);
    if (raw == NULL || head == NULL || out_size < 64) {
        if (raw != NULL)
            memory_unmap(raw);
        free(head);
        return 0;
    }
    for (int32_t y = 0; y < s->height; y++) {
        uint8_t *r = raw + (size_t)y * row;
        const uint32_t *p = s->pixels + (size_t)y * s->stride;
        r[0] = 1;                       /* Sub */
        uint8_t prev[3] = { 0, 0, 0 };
        for (int32_t x = 0; x < s->width; x++) {
            uint8_t c[3] = { (uint8_t)(p[x] >> 16), (uint8_t)(p[x] >> 8), (uint8_t)p[x] };
            for (int k = 0; k < 3; k++) {
                r[1 + x * 3 + k] = (uint8_t)(c[k] - prev[k]);
                prev[k] = c[k];
            }
        }
    }
    static const uint8_t signature[8] = { 0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A };
    memcpy(out, signature, 8);
    size_t at = 8;
    uint8_t *ihdr = out + at + 8;
    put32be(ihdr, (uint32_t)s->width);
    put32be(ihdr + 4, (uint32_t)s->height);
    ihdr[8] = 8;
    ihdr[9] = 2;                        /* RGB */
    ihdr[10] = ihdr[11] = ihdr[12] = 0;
    at = finish_chunk(out, at, "IHDR", 13);
    /* IDAT: zlib header, the deflate stream, Adler-32. */
    struct bits_lsb b = { .out = out + at + 8 + 2, .size = out_size - at - 8 - 2 - 4 - 24 };
    out[at + 8] = 0x78;
    out[at + 9] = 0x01;
    deflate_fixed(&b, raw, raw_size, head);
    size_t length = 2 + b.at + 4;
    if (!b.full)
        put32be(out + at + 8 + 2 + b.at, gfx_adler32(1, raw, raw_size));
    memory_unmap(raw);
    free(head);
    if (b.full)
        return 0;
    at = finish_chunk(out, at, "IDAT", length);
    at = finish_chunk(out, at, "IEND", 0);
    return at;
}
