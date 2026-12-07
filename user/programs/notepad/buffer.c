/*
 * buffer.c - the text of a document: a gap buffer with a line index.
 *
 * notepad.h explains the two structures (the text with a gap at the
 * editing place, and the index of '\n' offsets with a gap of its own).
 * This file is the only code that knows how they are laid out; everything
 * else asks for bytes, chunks, lines and offsets.
 *
 * WHY A GAP BUFFER
 * An editor edits where the caret is, again and again: type a word, fix
 * a letter, type more. With the gap at the caret, each keystroke is one
 * byte written into the gap - O(1) whatever the size of the file. Moving
 * the caret far away and typing costs one memmove of the text between the
 * old and the new place, once. A piece table or a rope would also do;
 * the gap buffer is the simplest structure that is fast for this pattern
 * (Emacs has used one for decades).
 *
 * MEMORY
 * All allocations go through np_malloc / np_realloc, which the self-test
 * can make fail on purpose. Every function that allocates does so BEFORE
 * changing anything, so a failure leaves the buffer as it was.
 *
 * SCANNING EIGHT BYTES AT A TIME
 * Loading, counting lines, measuring columns and searching all look at
 * every byte of the text. Done one byte at a time that is the slowest
 * thing Notepad does with a big file, so the scans below read a whole
 * 64-bit word and test all eight bytes with a few arithmetic operations
 * (the classic "has a zero byte" trick): a word with nothing interesting
 * in it - the common case - is skipped at once.
 */
#include "notepad.h"

_Static_assert(DOC_MAX_BYTES < UINT32_MAX / 2, "the line index stores 32-bit offsets");

/* ---------------------------------------------------- failure injection -- */

int np_fail_after = -1;

/* Should this allocation fail on purpose? (Only ever in the self-test.) */
static bool injected_failure(void)
{
    if (np_fail_after < 0)
        return false;
    if (np_fail_after == 0)
        return true;
    np_fail_after--;
    return false;
}

void *np_malloc(size_t size)
{
    if (injected_failure())
        return NULL;
    return malloc(size == 0 ? 1 : size);
}

void *np_realloc(void *pointer, size_t size)
{
    if (injected_failure())
        return NULL;
    return realloc(pointer, size == 0 ? 1 : size);
}

/* ------------------------------------------------------------ fast scans -- */

#define ONES  0x0101010101010101ull
#define HIGHS 0x8080808080808080ull

/* Unaligned 64-bit load (the compiler turns the memcpy into one move). */
static inline uint64_t load64(const char *p)
{
    uint64_t w;
    memcpy(&w, p, 8);
    return w;
}

/* A word with the high bit set in each byte of w that is zero. Exact
 * (no false positives), so it can also be used to count. */
static inline uint64_t zero_bytes(uint64_t w)
{
    return ~(((w & ~HIGHS) + ~HIGHS) | w | ~HIGHS);
}

size_t np_count_byte(const char *p, size_t n, char byte)
{
    uint64_t pattern = ONES * (uint8_t)byte;
    size_t count = 0, i = 0;
    for (; i + 8 <= n; i += 8) {
        uint64_t z = zero_bytes(load64(p + i) ^ pattern);
        /* z has one bit (0x80) per matching byte: shifted down to 1s,
         * a multiply adds them all up in the top byte. */
        if (z != 0)
            count += (size_t)(((z >> 7) * ONES) >> 56);
    }
    for (; i < n; i++)
        count += p[i] == byte;
    return count;
}

const char *np_find_byte(const char *p, size_t n, char byte)
{
    uint64_t pattern = ONES * (uint8_t)byte;
    size_t i = 0;
    for (; i + 8 <= n; i += 8) {
        uint64_t z = zero_bytes(load64(p + i) ^ pattern);
        if (z != 0)
            return p + i + (size_t)__builtin_ctzll(z) / 8;    /* little-endian */
    }
    for (; i < n; i++)
        if (p[i] == byte)
            return p + i;
    return NULL;
}

const char *np_find_byte_back(const char *p, size_t n, char byte)
{
    uint64_t pattern = ONES * (uint8_t)byte;
    size_t i = n;
    for (; i >= 8; i -= 8) {
        uint64_t z = zero_bytes(load64(p + i - 8) ^ pattern);
        if (z != 0)
            return p + i - 8 + (63 - (size_t)__builtin_clzll(z)) / 8;
    }
    while (i > 0) {
        i--;
        if (p[i] == byte)
            return p + i;
    }
    return NULL;
}

size_t np_simple_prefix(const char *p, size_t n)
{
    const uint64_t tabs = ONES * '\t', newlines = ONES * '\n';
    size_t i = 0;
    for (; i + 8 <= n; i += 8) {
        uint64_t w = load64(p + i);
        if ((w & HIGHS) != 0 || zero_bytes(w ^ tabs) != 0 || zero_bytes(w ^ newlines) != 0)
            break;
    }
    while (i < n && (uint8_t)p[i] < 0x80 && p[i] != '\t' && p[i] != '\n')
        i++;
    return i;
}

/* ---------------------------------------------------------------- UTF-8 -- */

static inline bool continuation(uint8_t b)
{
    return (b & 0xC0) == 0x80;
}

/*
 * Strict UTF-8 (RFC 3629): no "overlong" encodings (a character written
 * with more bytes than needed), no UTF-16 surrogates (U+D800-DFFF), nothing
 * above U+10FFFF. The checks on the SECOND byte for E0, ED, F0 and F4 are
 * what rule those out; every other lead byte accepts any continuation.
 */
uint32_t utf8_decode(const char *text, size_t length, size_t *size)
{
    const uint8_t *p = (const uint8_t *)text;
    *size = 1;
    if (length == 0) {
        *size = 0;
        return 0;
    }
    uint8_t b = p[0];
    if (b < 0x80)
        return b;
    size_t need;
    uint32_t c;
    uint8_t low = 0x80, high = 0xBF;        /* allowed range of byte 2 */
    if (b >= 0xC2 && b <= 0xDF) {
        need = 1;
        c = b & 0x1F;
    } else if (b >= 0xE0 && b <= 0xEF) {
        need = 2;
        c = b & 0x0F;
        if (b == 0xE0) low = 0xA0;          /* else overlong            */
        if (b == 0xED) high = 0x9F;         /* else a surrogate         */
    } else if (b >= 0xF0 && b <= 0xF4) {
        need = 3;
        c = b & 0x07;
        if (b == 0xF0) low = 0x90;          /* else overlong            */
        if (b == 0xF4) high = 0x8F;         /* else above U+10FFFF      */
    } else {
        return 0xFFFD;                      /* a stray continuation, C0, C1, F5+ */
    }
    if (length < need + 1 || p[1] < low || p[1] > high)
        return 0xFFFD;
    c = c << 6 | (p[1] & 0x3F);
    for (size_t i = 2; i <= need; i++) {
        if (!continuation(p[i]))
            return 0xFFFD;
        c = c << 6 | (p[i] & 0x3F);
    }
    *size = need + 1;
    return c;
}

/* ------------------------------------------------------------- the text -- */

void tb_init(struct text_buffer *tb)
{
    memset(tb, 0, sizeof *tb);
}

void tb_free(struct text_buffer *tb)
{
    free(tb->data);
    free(tb->newlines);
    tb_init(tb);
}

/* Entry k (0-based) of the line index, as an absolute offset. */
static inline size_t newline_at(const struct text_buffer *tb, size_t k)
{
    if (k < tb->nl_gap_start)
        return tb->newlines[k];
    return tb_length(tb) - tb->newlines[k + (tb->nl_gap_end - tb->nl_gap_start)];
}

static inline size_t newline_count(const struct text_buffer *tb)
{
    return tb->nl_capacity - (tb->nl_gap_end - tb->nl_gap_start);
}

/* A bigger capacity: at least `needed`, and grow by a fraction at a time
 * so a long run of small inserts costs O(1) each on average. Big blocks
 * grow by an eighth, not a half: growing means holding the old and the
 * new block at once, and for a 100 MB text that difference matters. */
static size_t grown(size_t current, size_t needed, size_t minimum)
{
    size_t c = current + (current > (16u << 20) ? current / 8 : current / 2);
    if (c < minimum)
        c = minimum;
    if (c < needed)
        c = needed;
    return c;
}

/* Make the line index's gap at least `extra` entries. */
static int reserve_newlines(struct text_buffer *tb, size_t extra)
{
    size_t gap = tb->nl_gap_end - tb->nl_gap_start;
    if (gap >= extra)
        return 0;
    size_t count = newline_count(tb);
    size_t capacity = grown(tb->nl_capacity, count + extra, 64);
    uint32_t *n = np_malloc(capacity * sizeof *n);
    if (n == NULL)
        return -ENOMEM;
    /* Front part stays at the start, back part moves to the new end; the
     * stored values don't change (front: offsets, back: distances). */
    size_t back = tb->nl_capacity - tb->nl_gap_end;
    if (tb->nl_gap_start > 0)
        memcpy(n, tb->newlines, tb->nl_gap_start * sizeof *n);
    if (back > 0)
        memcpy(n + capacity - back, tb->newlines + tb->nl_gap_end, back * sizeof *n);
    free(tb->newlines);
    tb->newlines = n;
    tb->nl_gap_end = capacity - back;
    tb->nl_capacity = capacity;
    return 0;
}

/* Make the text's gap at least `extra` bytes. */
static int reserve_bytes(struct text_buffer *tb, size_t extra)
{
    size_t gap = tb->gap_end - tb->gap_start;
    if (gap >= extra)
        return 0;
    size_t length = tb_length(tb);
    size_t capacity = grown(tb->capacity, length + extra, 4096);
    char *d = np_malloc(capacity);
    if (d == NULL)
        return -ENOMEM;
    size_t back = tb->capacity - tb->gap_end;
    if (tb->gap_start > 0)
        memcpy(d, tb->data, tb->gap_start);
    if (back > 0)
        memcpy(d + capacity - back, tb->data + tb->gap_end, back);
    free(tb->data);
    tb->data = d;
    tb->gap_end = capacity - back;
    tb->capacity = capacity;
    return 0;
}

int tb_reserve(struct text_buffer *tb, size_t bytes, size_t newlines)
{
    /* Both or neither: the index first (smaller), then the text. If the
     * text fails, the bigger index is harmless - it is just spare room. */
    int err = reserve_newlines(tb, newlines);
    if (err == 0)
        err = reserve_bytes(tb, bytes);
    return err;
}

int tb_adopt(struct text_buffer *tb, char *data, size_t length, size_t capacity,
             size_t newlines)
{
    size_t lines = newlines != SIZE_MAX ? newlines : np_count_byte(data, length, '\n');
    uint32_t *index = np_malloc((lines + 64) * sizeof *index);
    if (index == NULL)
        return -ENOMEM;
    tb_free(tb);
    /* All of the text before the gap, which sits at the end. */
    tb->data = data;
    tb->capacity = capacity;
    tb->gap_start = length;
    tb->gap_end = capacity;
    tb->newlines = index;
    tb->nl_capacity = lines + 64;
    size_t k = 0;
    const char *p = data, *end = data + length;
    while (k < lines) {
        const char *nl = np_find_byte(p, (size_t)(end - p), '\n');
        if (nl == NULL)
            break;
        index[k++] = (uint32_t)(nl - data);
        p = nl + 1;
    }
    tb->nl_gap_start = k;
    tb->nl_gap_end = tb->nl_capacity;
    return 0;
}

/*
 * Move the text's gap to pos. The bytes between the old and new place
 * hop across the gap: one memmove, of exactly the distance moved.
 */
static void move_gap(struct text_buffer *tb, size_t pos)
{
    size_t gap = tb->gap_end - tb->gap_start;
    if (pos < tb->gap_start) {
        size_t n = tb->gap_start - pos;
        memmove(tb->data + tb->gap_end - n, tb->data + pos, n);
    } else if (pos > tb->gap_start) {
        size_t n = pos - tb->gap_start;
        memmove(tb->data + tb->gap_start, tb->data + tb->gap_end, n);
    }
    tb->gap_start = pos;
    tb->gap_end = pos + gap;
}

/*
 * Move the line index's gap so the entries before it are exactly the
 * '\n's at offsets < pos. An entry crossing the gap is converted between
 * "offset" (front) and "distance from the end" (back). Must be called
 * with the CURRENT text length (before the text changes).
 */
static void move_newline_gap(struct text_buffer *tb, size_t pos)
{
    size_t length = tb_length(tb);
    while (tb->nl_gap_start > 0 && tb->newlines[tb->nl_gap_start - 1] >= pos) {
        uint32_t offset = tb->newlines[--tb->nl_gap_start];
        tb->newlines[--tb->nl_gap_end] = (uint32_t)(length - offset);
    }
    while (tb->nl_gap_end < tb->nl_capacity &&
           length - tb->newlines[tb->nl_gap_end] < pos) {
        uint32_t offset = (uint32_t)(length - tb->newlines[tb->nl_gap_end++]);
        tb->newlines[tb->nl_gap_start++] = offset;
    }
}

int tb_insert(struct text_buffer *tb, size_t pos, const char *text, size_t length)
{
    if (length == 0)
        return 0;
    size_t total = tb_length(tb);
    if (pos > total)
        pos = total;
    size_t lines = np_count_byte(text, length, '\n');
    int err = tb_reserve(tb, length, lines);
    if (err < 0)
        return err;
    /* Index first: its back entries are relative to the length, which
     * hasn't changed yet; afterwards both offset and length grow by
     * `length`, so those entries stay right without being touched. */
    move_newline_gap(tb, pos);
    for (const char *p = text, *end = text + length; lines > 0; lines--) {
        const char *nl = np_find_byte(p, (size_t)(end - p), '\n');
        tb->newlines[tb->nl_gap_start++] = (uint32_t)(pos + (size_t)(nl - text));
        p = nl + 1;
    }
    move_gap(tb, pos);
    memcpy(tb->data + tb->gap_start, text, length);
    tb->gap_start += length;
    return 0;
}

void tb_delete(struct text_buffer *tb, size_t pos, size_t length)
{
    size_t total = tb_length(tb);
    if (pos >= total || length == 0)
        return;
    if (length > total - pos)
        length = total - pos;
    /* The '\n's inside [pos, pos + length) are the first ones after the
     * index gap: drop them. Later ones keep their distance to the end. */
    move_newline_gap(tb, pos);
    while (tb->nl_gap_end < tb->nl_capacity &&
           total - tb->newlines[tb->nl_gap_end] < pos + length)
        tb->nl_gap_end++;
    move_gap(tb, pos);
    tb->gap_end += length;
}

const char *tb_chunk(const struct text_buffer *tb, size_t pos, size_t *length)
{
    if (pos < tb->gap_start) {
        *length = tb->gap_start - pos;
        return tb->data + pos;
    }
    size_t physical = pos + (tb->gap_end - tb->gap_start);
    if (physical >= tb->capacity) {
        *length = 0;
        return "";
    }
    *length = tb->capacity - physical;
    return tb->data + physical;
}

const char *tb_chunk_before(const struct text_buffer *tb, size_t pos, size_t *length)
{
    size_t total = tb_length(tb);
    if (pos > total)
        pos = total;
    if (pos == 0) {
        *length = 0;
        return "";
    }
    if (pos <= tb->gap_start) {
        *length = pos;
        return tb->data;
    }
    *length = pos - tb->gap_start;
    return tb->data + tb->gap_end;
}

size_t tb_copy(const struct text_buffer *tb, size_t pos, size_t length, char *out)
{
    size_t done = 0;
    while (done < length) {
        size_t n;
        const char *p = tb_chunk(tb, pos + done, &n);
        if (n == 0)
            break;
        if (n > length - done)
            n = length - done;
        memcpy(out + done, p, n);
        done += n;
    }
    return done;
}

uint32_t tb_char(const struct text_buffer *tb, size_t pos, size_t *size)
{
    size_t n;
    const char *p = tb_chunk(tb, pos, &n);
    if (n >= 4 || n == 0 || (uint8_t)p[0] < 0x80)
        return utf8_decode(p, n, size);
    /* A multi-byte character may straddle the gap: copy it together. */
    char bytes[4];
    size_t got = tb_copy(tb, pos, 4, bytes);
    return utf8_decode(bytes, got, size);
}

/* ---------------------------------------------------------------- lines -- */

size_t tb_line_start(const struct text_buffer *tb, size_t line)
{
    if (line == 0)
        return 0;
    size_t count = newline_count(tb);
    if (line > count)
        line = count;
    return newline_at(tb, line - 1) + 1;
}

size_t tb_line_end(const struct text_buffer *tb, size_t line)
{
    size_t count = newline_count(tb);
    return line < count ? newline_at(tb, line) : tb_length(tb);
}

size_t tb_line_of(const struct text_buffer *tb, size_t pos)
{
    /* How many '\n's are at offsets < pos: the first index whose entry is
     * >= pos (a lower bound, by binary search - the entries are sorted). */
    size_t low = 0, high = newline_count(tb);
    while (low < high) {
        size_t mid = low + (high - low) / 2;
        if (newline_at(tb, mid) < pos)
            low = mid + 1;
        else
            high = mid;
    }
    return low;
}
