/*
 * search.c - find, replace, and replace all.
 *
 * HOW A SEARCH RUNS
 * A match must start with the needle's first byte, so the search only
 * looks closely where that byte is: the text is scanned for it eight
 * bytes at a time (as in buffer.c), and each place found is compared in
 * full. Searching 50 MB for a word is one fast pass over it.
 *
 * IGNORING CASE
 * Letters are compared after "folding" both to lower case: ASCII,
 * Latin-1, Latin Extended-A (Polish, Czech...), Greek and Cyrillic. Every
 * pair folded here has the same length in UTF-8 in both cases, so a match
 * is always exactly as long as the needle. The first-byte scan still
 * works: for an ASCII letter the two cases differ only in bit 0x20, and
 * for the others in one bit of the lead byte, so one masked comparison
 * ((byte | bit) == value) finds both.
 *
 * REPLACE ALL is one edit: the span from the first match to the end of
 * the last is rebuilt in a new block (two passes: count, then copy, so no
 * list of matches is needed however many there are) and put in with
 * doc_replace_owned - so the whole replacement is ONE undo step, and the
 * text is never half replaced if memory runs out.
 */
#include "notepad.h"

/* ---------------------------------------------------------------- case -- */

static uint32_t fold(uint32_t c)
{
    if (c < 0x80)
        return c >= 'A' && c <= 'Z' ? c + 32 : c;
    if (c >= 0xC0 && c <= 0xDE && c != 0xD7)
        return c + 32;
    if ((c >= 0x100 && c <= 0x137) || (c >= 0x14A && c <= 0x177))
        return c | 1;                       /* even = upper, odd = lower */
    if ((c >= 0x139 && c <= 0x148) || (c >= 0x179 && c <= 0x17E))
        return (c & 1) ? c + 1 : c;         /* odd = upper, even = lower */
    if (c >= 0x391 && c <= 0x3A9 && c != 0x3A2)
        return c + 32;
    if (c >= 0x410 && c <= 0x42F)
        return c + 32;
    if (c >= 0x400 && c <= 0x40F)
        return c + 80;
    return c;
}

/* The other case of c (the inverse of fold, for lower-case letters). */
static uint32_t unfold(uint32_t c)
{
    if (c < 0x80)
        return c >= 'a' && c <= 'z' ? c - 32 : c;
    if (c >= 0xE0 && c <= 0xFE && c != 0xF7)
        return c - 32;
    if ((c >= 0x100 && c <= 0x137) || (c >= 0x14A && c <= 0x177))
        return c & ~1u;
    if ((c >= 0x139 && c <= 0x148) || (c >= 0x179 && c <= 0x17E))
        return (c & 1) ? c : c - 1;
    if (c >= 0x3B1 && c <= 0x3C9 && c != 0x3C2)
        return c - 32;
    if (c >= 0x430 && c <= 0x44F)
        return c - 32;
    if (c >= 0x450 && c <= 0x45F)
        return c - 80;
    return c;
}

/* ------------------------------------------------------- masked scans -- */

#define ONES  0x0101010101010101ull
#define HIGHS 0x8080808080808080ull

static inline uint64_t zero_bytes(uint64_t w)
{
    return ~(((w & ~HIGHS) + ~HIGHS) | w | ~HIGHS);
}

/* The first byte b of p[0..n) with (b | mask) == value, or NULL. */
static const char *find_masked(const char *p, size_t n, uint8_t mask, uint8_t value)
{
    if (mask == 0)
        return np_find_byte(p, n, (char)value);
    uint64_t m = ONES * mask, v = ONES * value;
    size_t i = 0;
    for (; i + 8 <= n; i += 8) {
        uint64_t w;
        memcpy(&w, p + i, 8);
        uint64_t z = zero_bytes((w | m) ^ v);
        if (z != 0)
            return p + i + (size_t)__builtin_ctzll(z) / 8;
    }
    for (; i < n; i++)
        if (((uint8_t)p[i] | mask) == value)
            return p + i;
    return NULL;
}

/* The last such byte, or NULL. */
static const char *find_masked_back(const char *p, size_t n, uint8_t mask, uint8_t value)
{
    if (mask == 0)
        return np_find_byte_back(p, n, (char)value);
    uint64_t m = ONES * mask, v = ONES * value;
    size_t i = n;
    for (; i >= 8; i -= 8) {
        uint64_t w;
        memcpy(&w, p + i - 8, 8);
        uint64_t z = zero_bytes((w | m) ^ v);
        if (z != 0)
            return p + i - 8 + (63 - (size_t)__builtin_clzll(z)) / 8;
    }
    while (i > 0) {
        i--;
        if (((uint8_t)p[i] | mask) == value)
            return p + i;
    }
    return NULL;
}

/* ------------------------------------------------------------ matching -- */

/* How to recognise a candidate: its first byte, after the mask. */
struct needle {
    const char *text;
    size_t      n;
    unsigned    flags;
    uint8_t     mask, value;
    bool        exact_first;    /* the mask finds exactly the right bytes */
};

static void prepare(struct needle *nd, const char *text, size_t n, unsigned flags)
{
    nd->text = text;
    nd->n = n;
    nd->flags = flags;
    nd->mask = 0;
    nd->value = (uint8_t)text[0];
    nd->exact_first = true;
    if (flags & FIND_CASE)
        return;
    size_t size;
    uint32_t c = utf8_decode(text, n, &size);
    uint32_t lower = fold(c), upper = unfold(lower);
    if (lower == upper)
        return;
    char a[4], b[4];
    gfx_utf8_encode(lower, a);
    gfx_utf8_encode(upper, b);
    uint8_t diff = (uint8_t)(a[0] ^ b[0]);
    if (diff == 0)
        return;                             /* same lead byte: plain scan */
    if ((diff & (diff - 1)) == 0) {
        nd->mask = diff;                    /* one bit apart: both at once */
        nd->value = (uint8_t)a[0] | diff;
    } else {
        nd->exact_first = false;            /* (no such pair is folded) */
        nd->mask = 0xFF;
        nd->value = 0xFF;
    }
}

/* Does the text at pos match? *end: where the match ends. */
static bool match_here(const struct document *doc, const struct needle *nd, size_t pos,
                       size_t *end)
{
    const struct text_buffer *tb = &doc->text;
    if (nd->n > tb_length(tb) - pos)
        return false;
    if (nd->flags & FIND_CASE) {
        size_t done = 0;
        while (done < nd->n) {
            size_t k;
            const char *p = tb_chunk(tb, pos + done, &k);
            if (k > nd->n - done)
                k = nd->n - done;
            if (memcmp(p, nd->text + done, k) != 0)
                return false;
            done += k;
        }
    } else {
        size_t i = 0, p = pos;
        while (i < nd->n) {
            size_t sn, sd;
            uint32_t cn = utf8_decode(nd->text + i, nd->n - i, &sn);
            uint32_t cd = tb_char(tb, p, &sd);
            if (sn != sd)
                return false;
            if (cn == 0xFFFD && sn == 1) {
                if (tb_byte(tb, p) != nd->text[i])
                    return false;           /* broken bytes match exactly */
            } else if (fold(cn) != fold(cd)) {
                return false;
            }
            i += sn;
            p += sd;
        }
    }
    *end = pos + nd->n;
    if (nd->flags & FIND_WORD) {
        size_t size;
        uint32_t first = utf8_decode(nd->text, nd->n, &size);
        size_t last_at = nd->n;
        while (last_at > 0 && ((uint8_t)nd->text[last_at - 1] & 0xC0) == 0x80)
            last_at--;
        if (last_at > 0)
            last_at--;
        uint32_t last = utf8_decode(nd->text + last_at, nd->n - last_at, &size);
        if (pos > 0 && doc_is_word_char(first)) {
            size_t before = doc_prev_char(doc, pos);
            if (doc_is_word_char(tb_char(tb, before, &size)))
                return false;
        }
        if (*end < tb_length(tb) && doc_is_word_char(last) &&
            doc_is_word_char(tb_char(tb, *end, &size)))
            return false;
    }
    return true;
}

bool doc_match_at(const struct document *doc, const char *needle, size_t n, size_t start,
                  unsigned flags, size_t *end)
{
    if (n == 0 || start > doc_length(doc))
        return false;
    struct needle nd;
    prepare(&nd, needle, n, flags);
    return match_here(doc, &nd, start, end);
}

/* The first match starting in [lo, hi] (inclusive), forwards. */
static bool scan_forward(const struct document *doc, const struct needle *nd, size_t lo,
                         size_t hi, size_t *start, size_t *end)
{
    const struct text_buffer *tb = &doc->text;
    size_t pos = lo;
    while (pos <= hi) {
        size_t k;
        const char *p = tb_chunk(tb, pos, &k);
        if (k == 0)
            break;
        if (k > hi - pos + 1)
            k = hi - pos + 1;
        const char *hit = nd->exact_first || nd->mask != 0xFF
                              ? find_masked(p, k, nd->mask, nd->value) : p;
        if (hit == NULL) {
            pos += k;
            continue;
        }
        size_t at = pos + (size_t)(hit - p);
        if (match_here(doc, nd, at, end)) {
            *start = at;
            return true;
        }
        pos = at + 1;
    }
    return false;
}

/* The last match starting in [lo, hi] (inclusive), backwards. */
static bool scan_backward(const struct document *doc, const struct needle *nd, size_t lo,
                          size_t hi, size_t *start, size_t *end)
{
    const struct text_buffer *tb = &doc->text;
    size_t top = hi + 1;                    /* candidates are < top */
    while (top > lo) {
        size_t k;
        const char *p = tb_chunk_before(tb, top, &k);
        if (k == 0)
            break;
        if (k > top - lo) {
            p += k - (top - lo);
            k = top - lo;
        }
        const char *hit = nd->exact_first || nd->mask != 0xFF
                              ? find_masked_back(p, k, nd->mask, nd->value) : p + k - 1;
        if (hit == NULL) {
            top -= k;
            continue;
        }
        size_t at = top - k + (size_t)(hit - p);
        if (match_here(doc, nd, at, end)) {
            *start = at;
            return true;
        }
        top = at;
    }
    return false;
}

bool doc_find_range(const struct document *doc, const char *needle, size_t n, size_t from,
                    size_t to, unsigned flags, size_t *start, size_t *end)
{
    size_t length = doc_length(doc);
    if (to > length)
        to = length;
    if (n == 0 || from >= to || n > length - from)
        return false;
    struct needle nd;
    prepare(&nd, needle, n, flags & (FIND_CASE | FIND_WORD));
    size_t last_start = length - n < to - 1 ? length - n : to - 1;
    return from <= last_start && scan_forward(doc, &nd, from, last_start, start, end);
}

bool doc_find(const struct document *doc, const char *needle, size_t n, size_t from,
              unsigned flags, size_t *start, size_t *end, bool *wrapped)
{
    size_t length = doc_length(doc);
    if (wrapped != NULL)
        *wrapped = false;
    if (n == 0 || n > length)
        return false;
    if (from > length)
        from = length;
    struct needle nd;
    prepare(&nd, needle, n, flags);
    size_t last_start = length - n;
    if (!(flags & FIND_BACKWARD)) {
        if (from <= last_start && scan_forward(doc, &nd, from, last_start, start, end))
            return true;
        if (!(flags & FIND_WRAP) || from == 0)
            return false;
        if (scan_forward(doc, &nd, 0, from - 1 < last_start ? from - 1 : last_start, start, end)) {
            if (wrapped != NULL)
                *wrapped = true;
            return true;
        }
        return false;
    }
    /* Backwards: a match ending at or before `from`. */
    if (from >= n && scan_backward(doc, &nd, 0, from - n, start, end))
        return true;
    if (!(flags & FIND_WRAP))
        return false;
    size_t lo = from >= n ? from - n + 1 : 0;
    if (lo <= last_start && scan_backward(doc, &nd, lo, last_start, start, end)) {
        if (wrapped != NULL)
            *wrapped = true;
        return true;
    }
    return false;
}

/* ---------------------------------------------------------- replace all -- */

int doc_replace_all(struct document *doc, const char *needle, size_t n, const char *replacement,
                    size_t rn, unsigned flags, size_t from, size_t to, size_t *count)
{
    *count = 0;
    size_t length = doc_length(doc);
    if (to > length)
        to = length;
    if (n == 0 || from >= to || n > to - from)
        return 0;
    if (doc->read_only)
        return -EROFS;
    struct needle nd;
    prepare(&nd, needle, n, flags & (FIND_CASE | FIND_WORD));

    /* Pass 1: how many, and the span they cover. */
    size_t found = 0, first = 0, last_end = 0, pos = from, s, e;
    while (pos + n <= to && scan_forward(doc, &nd, pos, to - n, &s, &e)) {
        if (found == 0)
            first = s;
        found++;
        last_end = e;
        pos = e;
    }
    if (found == 0)
        return 0;
    size_t span = last_end - first;
    if (rn > n && found > (doc_max_bytes - span) / (rn - n))
        return -EFBIG;
    size_t out_length = rn >= n ? span + found * (rn - n) : span - found * (n - rn);
    if (length - span + out_length > doc_max_bytes)
        return -EFBIG;
    char *out = np_malloc(out_length);
    if (out == NULL)
        return -ENOMEM;

    /* Pass 2: copy the text between the matches, and the replacements. */
    size_t w = 0;
    pos = first;
    while (pos < last_end && scan_forward(doc, &nd, pos, last_end - n, &s, &e)) {
        w += tb_copy(&doc->text, pos, s - pos, out + w);
        memcpy(out + w, replacement, rn);
        w += rn;
        pos = e;
    }
    int err = doc_replace_owned(doc, first, last_end, out, w);
    if (err == 0)
        *count = found;
    return err;
}
