/*
 * log_chain.c - the security store's logs as one SHA-256 chain. See
 * log_chain.h for the format and what it proves.
 *
 * Every byte read here may come from a file someone changed by hand: a
 * line is taken apart only within its own length, a link only when it is
 * exactly 64 lowercase hex digits after " chain=", and nothing is
 * believed about a line until its link has been computed again.
 */
#include "lib/log_chain.h"
#include "lib/sha256.h"
#include "lib/string.h"

static const char domain[] = "kovalen-log-chain-v1\n";

void log_chain_link(const uint8_t *previous, const char *body, size_t length,
                    uint8_t out[LOG_CHAIN_HASH])
{
    static const uint8_t zero[LOG_CHAIN_HASH];
    struct sha256 s;
    sha256_init(&s);
    sha256_update(&s, domain, sizeof domain - 1);
    sha256_update(&s, previous != NULL ? previous : zero, LOG_CHAIN_HASH);
    sha256_update(&s, body, length);
    sha256_final(&s, out);
}

static int hex_value(char c)
{
    if (c >= '0' && c <= '9')
        return c - '0';
    if (c >= 'a' && c <= 'f')
        return c - 'a' + 10;
    return -1;                          /* upper case too: one spelling only */
}

bool log_chain_parse(const char *line, size_t length, uint8_t chain[LOG_CHAIN_HASH],
                     size_t *body_length)
{
    if (length < LOG_CHAIN_SUFFIX)
        return false;
    size_t at = length - LOG_CHAIN_SUFFIX;
    if (memcmp(line + at, LOG_CHAIN_FIELD, LOG_CHAIN_FIELD_LEN) != 0)
        return false;
    const char *hex = line + at + LOG_CHAIN_FIELD_LEN;
    for (size_t i = 0; i < LOG_CHAIN_HASH; i++) {
        int high = hex_value(hex[2 * i]), low = hex_value(hex[2 * i + 1]);
        if (high < 0 || low < 0)
            return false;
        chain[i] = (uint8_t)(high << 4 | low);
    }
    *body_length = at;
    return true;
}

void log_chain_scan_tail(const char *tail, size_t size, bool whole, struct log_chain_end *end)
{
    memset(end, 0, sizeof *end);
    end->ends_cut = size > 0 && tail[size - 1] != '\n';
    /* Lines from the end backwards, to the last linked one. The first line
     * counts only when the tail is the whole file: otherwise it may be the
     * end of a longer one (then nothing is known: a restart). */
    size_t stop = size;
    unsigned stray_lines = 0;
    bool found = false;
    while (stop > 0) {
        size_t line_end = tail[stop - 1] == '\n' ? stop - 1 : stop;
        size_t start = line_end;
        while (start > 0 && tail[start - 1] != '\n')
            start--;
        if (start == 0 && !whole)
            return;
        size_t body;
        /* The same rule as the checker's: a line longer than any of ours
         * is not linked, whatever it ends with. */
        if (line_end - start <= LOG_CHAIN_LINE_MAX &&
            log_chain_parse(tail + start, line_end - start, end->chain.head, &body)) {
            found = true;
            /* The stray bytes start after this line's '\n' - or, if it
             * lost its '\n', there are none. */
            stop = line_end < size ? line_end + 1 : size;
            break;
        }
        stray_lines++;
        stop = start;
    }
    if (!found && !whole)
        return;
    end->chain.known = found;
    if (!found)
        stop = 0;                       /* the whole file is stray (pre-chain lines) */
    end->stray = size - stop;
    /* Bytes before any chain began are the log's older lines, not a
     * power cut's: nothing to attest. */
    end->attestable = found && end->stray > 0 && end->stray <= LOG_CHAIN_STRAY_MAX &&
                      stray_lines <= LOG_CHAIN_STRAY_LINES;
    if (end->attestable)
        sha256(tail + stop, end->stray, end->stray_hash);
}

static void put_hex(const uint8_t *bytes, char *out)
{
    static const char digits[] = "0123456789abcdef";
    for (size_t i = 0; i < LOG_CHAIN_HASH; i++) {
        out[2 * i] = digits[bytes[i] >> 4];
        out[2 * i + 1] = digits[bytes[i] & 15];
    }
}

/* The marker's text, "log-chain: N byte(s) after ..."; its length. */
#define MARKER_PREFIX "log-chain: "
#define MARKER_MIDDLE " byte(s) after the line before were left by an interrupted write (sha256 "
#define MARKER_MAX    (sizeof MARKER_PREFIX + 20 + sizeof MARKER_MIDDLE + LOG_CHAIN_HEX + 2)
static size_t marker_text(size_t bytes, const uint8_t hash[LOG_CHAIN_HASH], char *out)
{
    char digits[24];
    size_t n = 0, d = 0;
    do {
        digits[d++] = (char)('0' + bytes % 10);
        bytes /= 10;
    } while (bytes > 0);
    memcpy(out, MARKER_PREFIX, sizeof MARKER_PREFIX - 1);
    n = sizeof MARKER_PREFIX - 1;
    while (d > 0)
        out[n++] = digits[--d];
    memcpy(out + n, MARKER_MIDDLE, sizeof MARKER_MIDDLE - 1);
    n += sizeof MARKER_MIDDLE - 1;
    put_hex(hash, out + n);
    n += LOG_CHAIN_HEX;
    out[n++] = ')';
    return n;
}

/* Each line's length (without its '\n') and whether one follows. */
static size_t line_length(const char *in, size_t size, bool *newline)
{
    const char *nl = memchr(in, '\n', size);
    *newline = nl != NULL;
    return nl != NULL ? (size_t)(nl - in) : size;
}

size_t log_chain_sealed_size(const char *in, size_t in_size, const struct log_chain_end *end)
{
    size_t total = 0;
    if (end != NULL && end->ends_cut)
        total++;
    if (end != NULL && end->attestable)
        total += MARKER_MAX + LOG_CHAIN_SUFFIX + 1;
    for (size_t at = 0; at < in_size;) {
        bool newline;
        size_t n = line_length(in + at, in_size - at, &newline);
        total += n + LOG_CHAIN_SUFFIX + 1;
        at += n + (newline ? 1 : 0);
    }
    return total;
}

/* One line with its link at out[*used], the chain moved on. */
static void seal_line(struct log_chain *chain, const char *body, size_t length, char *out,
                      size_t *used)
{
    uint8_t link[LOG_CHAIN_HASH];
    log_chain_link(chain->known ? chain->head : NULL, body, length, link);
    memmove(out + *used, body, length);
    *used += length;
    memcpy(out + *used, LOG_CHAIN_FIELD, LOG_CHAIN_FIELD_LEN);
    *used += LOG_CHAIN_FIELD_LEN;
    put_hex(link, out + *used);
    *used += LOG_CHAIN_HEX;
    out[(*used)++] = '\n';
    memcpy(chain->head, link, sizeof link);
    chain->known = true;
}

size_t log_chain_seal(struct log_chain *chain, const struct log_chain_end *end, const char *in,
                      size_t in_size, char *out, size_t capacity)
{
    if (log_chain_sealed_size(in, in_size, end) > capacity)
        return 0;
    struct log_chain next = *chain;
    size_t used = 0;
    if (end != NULL && end->ends_cut)
        out[used++] = '\n';
    if (end != NULL && end->attestable) {
        char marker[MARKER_MAX];
        size_t n = marker_text(end->stray, end->stray_hash, marker);
        seal_line(&next, marker, n, out, &used);
    }
    for (size_t at = 0; at < in_size;) {
        bool newline;
        size_t n = line_length(in + at, in_size - at, &newline);
        seal_line(&next, in + at, n, out, &used);
        at += n + (newline ? 1 : 0);
    }
    *chain = next;
    return used;
}

/* ------------------------------------------------------------ checking -- */

void log_chain_verify_begin(struct log_chain_verify *v)
{
    memset(v, 0, sizeof *v);
}

static void place(struct log_chain_place *p, const char *file, uint64_t line)
{
    strlcpy(p->file, file != NULL ? file : "", sizeof p->file);
    p->line = line;
}

static void count_cut(struct log_chain_verify *v, uint64_t lines, const struct log_chain_place *at)
{
    if (v->cut == 0)
        v->first_cut = *at;
    v->cut += lines;
}

static void count_broken(struct log_chain_verify *v, const struct log_chain_place *at)
{
    if (v->broken == 0)
        v->first_broken = *at;
    v->broken++;
}

/* Does the linked line body[0..length) attest exactly the pending bytes?
 * The bytes the writer saw end either at a cut line's last byte (it then
 * wrote the '\n' itself) or after a '\n': both are tried. */
static bool attests_pending(struct log_chain_verify *v, const char *body, size_t length)
{
    char want[MARKER_MAX];
    uint8_t hash[LOG_CHAIN_HASH];
    struct sha256 s = v->pending_hash;
    sha256_final(&s, hash);
    size_t n = marker_text(v->pending_bytes, hash, want);
    if (n == length && memcmp(want, body, n) == 0)
        return true;
    s = v->pending_hash;
    sha256_update(&s, "\n", 1);
    sha256_final(&s, hash);
    n = marker_text(v->pending_bytes + 1, hash, want);
    return n == length && memcmp(want, body, n) == 0;
}

void log_chain_verify_line(struct log_chain_verify *v, const char *file, uint64_t line_number,
                           const char *line, size_t length, bool terminated)
{
    v->lines++;
    v->cut_at_end = false;              /* only the very last lines count */
    uint8_t chain[LOG_CHAIN_HASH];
    size_t body;
    bool linked = length <= LOG_CHAIN_LINE_MAX && log_chain_parse(line, length, chain, &body);
    if (!linked) {
        if (!v->chain.known) {
            v->before_chain++;          /* before the chain began */
            return;
        }
        /* Unchained: the next linked line says what it was. */
        if (v->pending == 0) {
            sha256_init(&v->pending_hash);
            v->pending_bytes = 0;
            place(&v->pending_at, file, line_number);
        } else {
            sha256_update(&v->pending_hash, "\n", 1);
            v->pending_bytes++;
        }
        sha256_update(&v->pending_hash, line, length);
        v->pending_bytes += length;
        v->pending++;
        v->cut_at_end = true;
        return;
    }
    /* A linked line that lost only its '\n' (the cut came just before
     * it): its link is all there, so it is checked like any. */
    if (!terminated)
        v->cut_at_end = true;

    uint8_t expect[LOG_CHAIN_HASH], fresh[LOG_CHAIN_HASH];
    log_chain_link(NULL, line, body, fresh);
    bool starts = memcmp(fresh, chain, LOG_CHAIN_HASH) == 0;
    bool continues = false;
    if (v->chain.known) {
        log_chain_link(v->chain.head, line, body, expect);
        continues = memcmp(expect, chain, LOG_CHAIN_HASH) == 0;
    }
    struct log_chain_place here;
    place(&here, file, line_number);
    if (v->pending > 0) {
        /* Lines without a link before this one: an interrupted write
         * this line attests - or lines put in by hand. */
        if (continues && attests_pending(v, line, body))
            count_cut(v, v->pending, &v->pending_at);
        else if (starts && !continues)
            count_cut(v, v->pending, &v->pending_at);   /* a restart: said below */
        else
            count_broken(v, &v->pending_at);
        v->pending = 0;
    }
    if (continues) {
        v->linked++;
    } else if (!v->chain.known) {
        /* The first linked line: the chain's real start, or the oldest
         * line left after older copies were rotated away. */
        v->linked++;
        if (!starts)
            v->started_mid_chain = true;
    } else if (starts) {
        if (v->restarts == 0)
            v->first_restart = here;
        v->restarts++;
    } else {
        /* An edit, a removal, an insertion. Checking goes on from this
         * line's link, to count the rest. */
        count_broken(v, &here);
    }
    memcpy(v->chain.head, chain, LOG_CHAIN_HASH);
    v->chain.known = true;
}

void log_chain_verify_end(struct log_chain_verify *v)
{
    /* Unchained lines at the very end: an interrupted write the next one
     * will attest - or lines added by hand. Counted as cut, flagged
     * cut_at_end; the report says both. */
    if (v->pending > 0) {
        count_cut(v, v->pending, &v->pending_at);
        v->pending = 0;
        v->cut_at_end = true;
    }
}
