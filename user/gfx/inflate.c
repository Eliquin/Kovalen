/*
 * inflate.c - unpacking DEFLATE and zlib data. See inflate.h.
 *
 * READING BITS
 * DEFLATE packs its codes into bytes starting from the LOWEST bit. We
 * keep up to 64 bits in a "bit buffer" (the next bit is bit 0) and top it
 * up a byte at a time. Past the end of the input, zero bytes are fed in
 * and counted ("overrun"): the decoding loops never need to check for
 * the end themselves, and a stream that really used those bytes is
 * reported as cut off.
 *
 * HUFFMAN CODES
 * A code table only gives the LENGTH of each symbol's code; the codes
 * themselves follow from the lengths ("canonical" Huffman: shorter codes
 * first, and within one length in symbol order). To decode quickly, a
 * table indexed by the next FAST_BITS bits of input gives the symbol and
 * its length at once for every code up to FAST_BITS long - nearly all of
 * them. Longer codes (rare) are decoded bit by bit, counting how many
 * codes there are of each length. The codes are stored with their first
 * bit in the lowest position, so the fast table is filled with the codes'
 * bits reversed.
 */
#include "gfx/inflate.h"
#include "gfx/decode.h"
#include "lib/string.h"
#include "lib/crc32_table.h"

#define FAST_BITS   10
#define MAX_BITS    15
#define MAX_LITLEN  288
#define MAX_DIST    32

/* ------------------------------------------------------------ checksums -- */

uint32_t gfx_adler32(uint32_t adler, const void *data, size_t size)
{
    const uint8_t *p = data;
    uint32_t a = adler & 0xFFFF, b = adler >> 16;
    while (size > 0) {
        /* 5552 bytes is the most that can be summed before b could
         * overflow 32 bits, so the slow modulo runs only that often. */
        size_t n = size < 5552 ? size : 5552;
        size -= n;
        while (n-- > 0) {
            a += *p++;
            b += a;
        }
        a %= 65521;
        b %= 65521;
    }
    return b << 16 | a;
}

/* The table is src/lib's constant one (crc32_table.h, K442: this file
 * used to build its own copy on first use, and two threads could race to
 * build it). The loop is crc32()'s; it is repeated here rather than
 * called because the musl bridge library builds user/gfx without
 * src/lib/crc32.c, and a `crc32` symbol there would collide with zlib's. */
uint32_t gfx_crc32(uint32_t crc, const void *data, size_t size)
{
    const uint8_t *p = data;
    crc = ~crc;
    while (size-- > 0)
        crc = crc32_table[(crc ^ *p++) & 0xFF] ^ (crc >> 8);
    return ~crc;
}

/* ------------------------------------------------------------- the bits -- */

struct bits {
    const uint8_t *p, *start, *end;
    uint64_t buffer;                /* the next bit is bit 0              */
    unsigned count;                 /* valid bits in the buffer           */
    size_t   overrun;               /* zero bytes fed in past the end     */
};

/* Top the buffer up to at least 56 bits. */
static inline void refill(struct bits *b)
{
    while (b->count <= 56) {
        uint64_t byte = 0;
        if (b->p < b->end)
            byte = *b->p++;
        else
            b->overrun++;
        b->buffer |= byte << b->count;
        b->count += 8;
    }
}

static inline uint32_t peek(const struct bits *b, unsigned n)
{
    return (uint32_t)(b->buffer & ((1ull << n) - 1));
}

static inline void drop(struct bits *b, unsigned n)
{
    b->buffer >>= n;
    b->count -= n;
}

/* n (<= 32) bits; the buffer must hold them. */
static inline uint32_t take(struct bits *b, unsigned n)
{
    uint32_t v = peek(b, n);
    drop(b, n);
    return v;
}

/* Did decoding use bytes that aren't there? (A few zero bytes of
 * look-ahead in the buffer are fine; consuming them is not.) */
static inline bool past_end(const struct bits *b)
{
    return b->overrun * 8 > b->count;
}

/* Skip to the next byte boundary and give the whole bytes still in the
 * buffer back to the input, so stored data can be copied directly. */
static void align_and_unread(struct bits *b)
{
    drop(b, b->count & 7);
    size_t unread = b->count / 8;
    if (b->overrun >= unread) {
        b->overrun -= unread;
    } else {
        b->p -= unread - b->overrun;
        b->overrun = 0;
    }
    b->buffer = 0;
    b->count = 0;
}

/* --------------------------------------------------------- the output -- */

struct output {
    uint8_t *data;
    size_t   length, capacity;
    size_t   max;                   /* growable: never more than this     */
    bool     grow;
};

/* Make room for n more bytes. GFX_INFLATE_OK, _FULL (a fixed buffer has
 * less), _TOO_LARGE or _NO_MEMORY (growing failed). */
static int room(struct output *o, size_t n)
{
    if (o->capacity - o->length >= n)
        return GFX_INFLATE_OK;
    if (!o->grow)
        return GFX_INFLATE_FULL;
    if (n > o->max - o->length)
        return GFX_INFLATE_TOO_LARGE;
    size_t want = o->capacity < 4096 ? 4096 : o->capacity;
    while (want - o->length < n)
        want = want > o->max / 2 ? o->max : want * 2;
    if (want > o->max)
        want = o->max;
    uint8_t *bigger = dec_alloc(want);
    if (bigger == NULL)
        return GFX_INFLATE_NO_MEMORY;
    if (o->length > 0)
        memcpy(bigger, o->data, o->length);
    dec_free(o->data);
    o->data = bigger;
    o->capacity = want;
    return GFX_INFLATE_OK;
}

/* ------------------------------------------------------ Huffman tables -- */

struct huffman {
    /* fast[next FAST_BITS bits] = length << 9 | symbol; 0 = longer code */
    uint16_t fast[1 << FAST_BITS];
    uint16_t count[MAX_BITS + 1];   /* codes of each length               */
    uint16_t symbols[MAX_LITLEN];   /* symbols in code order              */
};

static uint32_t reverse_bits(uint32_t code, unsigned length)
{
    uint32_t r = 0;
    for (unsigned i = 0; i < length; i++, code >>= 1)
        r = r << 1 | (code & 1);
    return r;
}

/* Build the table for symbols 0..n-1 with code lengths `lengths` (0 =
 * not used). Fails for an over-full set (more codes than bit patterns).
 * An incomplete set is allowed (DEFLATE uses one for a single distance
 * code); a bit pattern without a symbol is caught while decoding. */
static bool build(struct huffman *h, const uint8_t *lengths, unsigned n)
{
    memset(h->count, 0, sizeof h->count);
    for (unsigned s = 0; s < n; s++)
        h->count[lengths[s]]++;
    h->count[0] = 0;
    int left = 1;
    for (unsigned len = 1; len <= MAX_BITS; len++) {
        left = left * 2 - h->count[len];
        if (left < 0)
            return false;
    }
    uint16_t offset[MAX_BITS + 2];
    offset[1] = 0;
    for (unsigned len = 1; len <= MAX_BITS; len++)
        offset[len + 1] = (uint16_t)(offset[len] + h->count[len]);
    for (unsigned s = 0; s < n; s++)
        if (lengths[s] != 0)
            h->symbols[offset[lengths[s]]++] = (uint16_t)s;

    memset(h->fast, 0, sizeof h->fast);
    uint32_t code = 0;
    unsigned index = 0;
    for (unsigned len = 1; len <= FAST_BITS; len++) {
        for (unsigned i = 0; i < h->count[len]; i++, index++, code++) {
            uint16_t entry = (uint16_t)(len << 9 | h->symbols[index]);
            for (uint32_t at = reverse_bits(code, len); at < (1u << FAST_BITS); at += 1u << len)
                h->fast[at] = entry;
        }
        code <<= 1;
    }
    return true;
}

/* The next symbol, or -1 for a bit pattern no symbol has. The buffer
 * must hold at least MAX_BITS bits. */
static inline int decode_symbol(struct bits *b, const struct huffman *h)
{
    uint16_t entry = h->fast[peek(b, FAST_BITS)];
    if (entry != 0) {
        drop(b, entry >> 9);
        return entry & 0x1FF;
    }
    /* A long code: walk the lengths. `code - first` is the code's
     * position among the codes of this length. */
    int code = 0, first = 0, index = 0;
    for (unsigned len = 1; len <= MAX_BITS; len++) {
        code |= (int)((b->buffer >> (len - 1)) & 1);
        int count = h->count[len];
        if (code - first < count) {
            drop(b, len);
            return h->symbols[index + code - first];
        }
        index += count;
        first = (first + count) << 1;
        code <<= 1;
    }
    return -1;
}

/* ------------------------------------------------------------- blocks -- */

static const uint16_t length_base[29] = {
    3, 4, 5, 6, 7, 8, 9, 10, 11, 13, 15, 17, 19, 23, 27, 31,
    35, 43, 51, 59, 67, 83, 99, 115, 131, 163, 195, 227, 258,
};
static const uint8_t length_extra[29] = {
    0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 2, 3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0,
};
static const uint16_t distance_base[30] = {
    1, 2, 3, 4, 5, 7, 9, 13, 17, 25, 33, 49, 65, 97, 129, 193,
    257, 385, 513, 769, 1025, 1537, 2049, 3073, 4097, 6145, 8193, 12289, 16385, 24577,
};
static const uint8_t distance_extra[30] = {
    0, 0, 0, 0, 1, 1, 2, 2, 3, 3, 4, 4, 5, 5, 6, 6, 7, 7, 8, 8,
    9, 9, 10, 10, 11, 11, 12, 12, 13, 13,
};

static int stored_block(struct bits *b, struct output *o)
{
    align_and_unread(b);
    if (b->end - b->p < 4)
        return GFX_INFLATE_TRUNCATED;
    uint32_t len = dec_le16(b->p), nlen = dec_le16(b->p + 2);
    b->p += 4;
    if ((len ^ 0xFFFF) != nlen)
        return GFX_INFLATE_CORRUPT;
    size_t have = (size_t)(b->end - b->p);
    size_t n = len < have ? len : have;
    int r = room(o, n);
    if (r == GFX_INFLATE_FULL)
        n = o->capacity - o->length;
    else if (r != GFX_INFLATE_OK)
        return r;
    memcpy(o->data + o->length, b->p, n);
    o->length += n;
    b->p += n;
    if (r == GFX_INFLATE_FULL)
        return GFX_INFLATE_FULL;
    return n < len ? GFX_INFLATE_TRUNCATED : GFX_INFLATE_OK;
}

/* Copy `length` bytes from `distance` back (they may overlap: distance 1
 * repeats one byte). The room has been made. */
static inline void copy_match(uint8_t *at, size_t distance, size_t length)
{
    const uint8_t *from = at - distance;
    if (distance >= 8) {
        while (length >= 8) {
            memcpy(at, from, 8);
            at += 8;
            from += 8;
            length -= 8;
        }
    }
    while (length-- > 0)
        *at++ = *from++;
}

static int huffman_block(struct bits *b, struct output *o, const struct huffman *lit,
                         const struct huffman *dist)
{
    for (;;) {
        /* 48 bits are enough for a whole length/distance pair. */
        if (b->count < 48)
            refill(b);
        if (past_end(b))
            return GFX_INFLATE_TRUNCATED;
        int sym = decode_symbol(b, lit);
        if (sym < 0)
            return GFX_INFLATE_CORRUPT;
        if (sym < 256) {
            int r = room(o, 1);
            if (r != GFX_INFLATE_OK)
                return r;
            o->data[o->length++] = (uint8_t)sym;
            continue;
        }
        if (sym == 256)
            return GFX_INFLATE_OK;
        sym -= 257;
        if (sym >= 29)
            return GFX_INFLATE_CORRUPT;
        size_t length = length_base[sym] + take(b, length_extra[sym]);
        int dsym = decode_symbol(b, dist);
        if (dsym < 0 || dsym >= 30)
            return GFX_INFLATE_CORRUPT;
        size_t distance = distance_base[dsym] + take(b, distance_extra[dsym]);
        if (distance > o->length)
            return GFX_INFLATE_CORRUPT;
        int r = room(o, length);
        if (r == GFX_INFLATE_FULL) {
            copy_match(o->data + o->length, distance, o->capacity - o->length);
            o->length = o->capacity;
            return GFX_INFLATE_FULL;
        }
        if (r != GFX_INFLATE_OK)
            return r;
        copy_match(o->data + o->length, distance, length);
        o->length += length;
    }
}

static void fixed_tables(struct huffman *lit, struct huffman *dist)
{
    uint8_t lengths[MAX_LITLEN];
    unsigned s = 0;
    for (; s < 144; s++) lengths[s] = 8;
    for (; s < 256; s++) lengths[s] = 9;
    for (; s < 280; s++) lengths[s] = 7;
    for (; s < 288; s++) lengths[s] = 8;
    build(lit, lengths, MAX_LITLEN);
    for (s = 0; s < 30; s++) lengths[s] = 5;
    build(dist, lengths, 30);
}

/* A dynamic block's tables: first the code lengths of the "code length
 * code" (in a fixed odd order), then with it the lengths of the literal/
 * length and distance codes, run-length coded (16 = repeat the previous
 * length, 17/18 = runs of zeros). */
static int dynamic_tables(struct bits *b, struct huffman *lit, struct huffman *dist)
{
    static const uint8_t order[19] = {
        16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2, 14, 1, 15,
    };
    refill(b);
    unsigned hlit = take(b, 5) + 257, hdist = take(b, 5) + 1, hclen = take(b, 4) + 4;
    if (hlit > 286 || hdist > 30)
        return GFX_INFLATE_CORRUPT;
    uint8_t lengths[MAX_LITLEN + MAX_DIST];
    memset(lengths, 0, 19);
    for (unsigned i = 0; i < hclen; i++) {
        refill(b);
        lengths[order[i]] = (uint8_t)take(b, 3);
    }
    struct huffman *code_length = lit;     /* borrowed: built again below */
    if (!build(code_length, lengths, 19))
        return GFX_INFLATE_CORRUPT;
    unsigned total = hlit + hdist;
    unsigned i = 0;
    while (i < total) {
        refill(b);
        if (past_end(b))
            return GFX_INFLATE_TRUNCATED;
        int sym = decode_symbol(b, code_length);
        if (sym < 0)
            return GFX_INFLATE_CORRUPT;
        if (sym < 16) {
            lengths[i++] = (uint8_t)sym;
            continue;
        }
        unsigned repeat;
        uint8_t value = 0;
        if (sym == 16) {
            if (i == 0)
                return GFX_INFLATE_CORRUPT;
            value = lengths[i - 1];
            repeat = 3 + take(b, 2);
        } else if (sym == 17) {
            repeat = 3 + take(b, 3);
        } else {
            repeat = 11 + take(b, 7);
        }
        if (repeat > total - i)
            return GFX_INFLATE_CORRUPT;
        while (repeat-- > 0)
            lengths[i++] = value;
    }
    if (lengths[256] == 0)                 /* no end-of-block code */
        return GFX_INFLATE_CORRUPT;
    if (!build(lit, lengths, hlit) || !build(dist, lengths + hlit, hdist))
        return GFX_INFLATE_CORRUPT;
    return GFX_INFLATE_OK;
}

/* The DEFLATE blocks, up to and including the last one. */
static int deflate_stream(struct bits *b, struct output *o)
{
    /* The tables are big (about 3 KB): kept off the stack. */
    struct huffman *tables = dec_alloc(2 * sizeof *tables);
    if (tables == NULL)
        return GFX_INFLATE_NO_MEMORY;
    struct huffman *lit = &tables[0], *dist = &tables[1];
    int r = GFX_INFLATE_OK;
    bool last = false;
    while (!last && r == GFX_INFLATE_OK) {
        refill(b);
        if (past_end(b)) {
            r = GFX_INFLATE_TRUNCATED;
            break;
        }
        last = take(b, 1);
        unsigned type = take(b, 2);
        if (type == 0) {
            r = stored_block(b, o);
        } else if (type == 1) {
            fixed_tables(lit, dist);
            r = huffman_block(b, o, lit, dist);
        } else if (type == 2) {
            r = dynamic_tables(b, lit, dist);
            if (r == GFX_INFLATE_OK)
                r = huffman_block(b, o, lit, dist);
        } else {
            r = GFX_INFLATE_CORRUPT;
        }
    }
    dec_free(tables);
    return r;
}

static int run(const void *in, size_t in_size, struct output *o, size_t *in_used,
               unsigned flags)
{
    struct bits b = { .p = in, .start = in, .end = (const uint8_t *)in + in_size };
    if (flags & GFX_INFLATE_ZLIB) {
        if (in_size < 2)
            return GFX_INFLATE_TRUNCATED;
        uint32_t cmf = b.p[0], flg = b.p[1];
        /* Method 8 (deflate), window at most 32 KB, check bits, and no
         * preset dictionary (PNG never uses one). */
        if ((cmf & 15) != 8 || (cmf >> 4) > 7 || (cmf * 256 + flg) % 31 != 0 || (flg & 0x20))
            return GFX_INFLATE_CORRUPT;
        b.p += 2;
    }
    int r = deflate_stream(&b, o);
    if (r == GFX_INFLATE_OK && past_end(&b))
        r = GFX_INFLATE_TRUNCATED;
    if (r == GFX_INFLATE_OK || r == GFX_INFLATE_FULL)
        align_and_unread(&b);
    if (r == GFX_INFLATE_OK && (flags & GFX_INFLATE_ZLIB)) {
        if (b.end - b.p < 4) {
            r = GFX_INFLATE_TRUNCATED;
        } else {
            if (dec_be32(b.p) != gfx_adler32(1, o->data, o->length))
                r = GFX_INFLATE_CHECKSUM;
            b.p += 4;
        }
    }
    if (in_used != NULL)
        *in_used = (size_t)(b.p - b.start);
    return r;
}

int gfx_inflate(const void *in, size_t in_size, void *out, size_t out_size,
                size_t *out_length, size_t *in_used, unsigned flags)
{
    struct output o = { .data = out, .capacity = out_size };
    int r = run(in, in_size, &o, in_used, flags);
    if (out_length != NULL)
        *out_length = o.length;
    return r;
}

int gfx_inflate_alloc(const void *in, size_t in_size, size_t max_size, void **out,
                      size_t *out_length, unsigned flags)
{
    struct output o = { .grow = true, .max = max_size };
    int r = run(in, in_size, &o, NULL, flags);
    if (r < 0 || r == GFX_INFLATE_FULL) {
        dec_free(o.data);
        o.data = NULL;
        o.length = 0;
        if (r == GFX_INFLATE_FULL)
            r = GFX_INFLATE_TOO_LARGE;
    }
    *out = o.data;
    if (out_length != NULL)
        *out_length = o.length;
    return r;
}
