/*
 * json_write.c - the /bin commands' JSON writer and strict reader
 * (json_write.h; K1790, docs/JSON_OUTPUT.md). Pure: the host test runs
 * exactly this code.
 *
 * The writer was command.c's own until K1790; it moved here, unchanged in
 * what it writes, so it can be tested on the host and used by programs
 * that are not /bin commands. Strings go through json_text.c, the one
 * escaper (also fuzzed through tools/fuzz/taskmgr).
 */
#include "json_write.h"
#include "json_text.h"

static void put(struct json_writer *w, const char *data, size_t size)
{
    w->sink(w->context, data, size);
}

static size_t text_length(const char *s)
{
    size_t n = 0;
    while (s[n] != '\0')
        n++;
    return n;
}

static void put_quoted(struct json_writer *w, const char *text, size_t length)
{
    put(w, "\"", 1);
    const unsigned char *p = (const unsigned char *)text;
    while (length > 0) {
        char piece[JSON_TEXT_PIECE_MAX];
        size_t used;
        size_t n = json_text_piece(p, length, piece, &used);
        put(w, piece, n);
        p += used;
        length -= used;
    }
    put(w, "\"", 1);
}

/* A comma when needed, then "key": inside an object. False (nothing
 * written, `misused` set) when the key doesn't fit where it is. */
static bool begin_value(struct json_writer *w, const char *key)
{
    if (w->depth > JSON_WRITE_DEPTH) {
        w->misused = true;
        return false;
    }
    if (w->depth == 0) {
        if (key != NULL) {
            w->misused = true;
            return false;
        }
        return true;
    }
    bool object = w->closer[w->depth - 1] == '}';
    if (object != (key != NULL)) {
        w->misused = true;              /* a key in an array, or none in an object */
        return false;
    }
    if (w->comma[w->depth - 1])
        put(w, ",", 1);
    w->comma[w->depth - 1] = true;
    if (key != NULL) {
        put_quoted(w, key, text_length(key));
        put(w, ":", 1);
    }
    return true;
}

void json_write_start(struct json_writer *w, json_sink sink, void *context)
{
    w->sink = sink;
    w->context = context;
    w->depth = 0;
    w->misused = false;
    for (unsigned i = 0; i < JSON_WRITE_DEPTH; i++) {
        w->comma[i] = false;
        w->closer[i] = '\0';
    }
}

void json_write_string(struct json_writer *w, const char *key, const char *value,
                       size_t length)
{
    if (begin_value(w, key))
        put_quoted(w, value, length);
}

/* The decimal digits of v into the end of buf; returns where they start. */
static char *digits(uint64_t v, char *end)
{
    char *p = end;
    do {
        *--p = (char)('0' + v % 10);
        v /= 10;
    } while (v != 0);
    return p;
}

void json_write_uint(struct json_writer *w, const char *key, uint64_t value)
{
    if (!begin_value(w, key))
        return;
    char buf[24];
    char *p = digits(value, buf + sizeof buf);
    put(w, p, (size_t)(buf + sizeof buf - p));
}

void json_write_int(struct json_writer *w, const char *key, int64_t value)
{
    if (!begin_value(w, key))
        return;
    char buf[24];
    /* The magnitude as unsigned: -INT64_MIN does not fit an int64_t. */
    uint64_t magnitude = value < 0 ? (uint64_t)0 - (uint64_t)value : (uint64_t)value;
    char *p = digits(magnitude, buf + sizeof buf);
    if (value < 0)
        *--p = '-';
    put(w, p, (size_t)(buf + sizeof buf - p));
}

void json_write_bool(struct json_writer *w, const char *key, bool value)
{
    if (begin_value(w, key))
        put(w, value ? "true" : "false", value ? 4 : 5);
}

void json_write_null(struct json_writer *w, const char *key)
{
    if (begin_value(w, key))
        put(w, "null", 4);
}

void json_write_open(struct json_writer *w, const char *key, char bracket)
{
    if ((bracket != '{' && bracket != '[') || w->depth >= JSON_WRITE_DEPTH) {
        w->misused = true;              /* deeper than any command needs: a bug */
        return;
    }
    if (!begin_value(w, key))
        return;
    put(w, bracket == '{' ? "{" : "[", 1);
    w->closer[w->depth] = bracket == '{' ? '}' : ']';
    w->comma[w->depth++] = false;
}

void json_write_close(struct json_writer *w)
{
    if (w->depth == 0) {
        w->misused = true;
        return;
    }
    w->depth--;
    put(w, &w->closer[w->depth], 1);
}

void json_write_close_to(struct json_writer *w, unsigned depth)
{
    while (w->depth > depth)
        json_write_close(w);
}

bool json_write_in_array(const struct json_writer *w)
{
    return w->depth > 0 && w->closer[w->depth - 1] == ']';
}

/* ------------------------------------------------- the strict reader -- */

/* Each returns where the value it read ends, or NULL (not JSON). */
static const char *skip_space(const char *p)
{
    while (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r')
        p++;
    return p;
}

static bool is_hex(char h)
{
    return (h >= '0' && h <= '9') || (h >= 'a' && h <= 'f') || (h >= 'A' && h <= 'F');
}

static bool starts(const char *p, const char *word)
{
    while (*word != '\0')
        if (*p++ != *word++)
            return false;
    return true;
}

static const char *read_value(const char *p, int depth);

static const char *read_string(const char *p)
{
    if (*p++ != '"')
        return NULL;
    while (*p != '"') {
        unsigned char ch = (unsigned char)*p;
        if (ch < 0x20)
            return NULL;                /* a raw control character, or the end */
        if (ch == '\\') {
            p++;
            if (*p == 'u') {
                for (int i = 1; i <= 4; i++)
                    if (!is_hex(p[i]))
                        return NULL;
                p += 4;
            } else if (!(*p == '"' || *p == '\\' || *p == '/' || *p == 'b' || *p == 'f' ||
                         *p == 'n' || *p == 'r' || *p == 't')) {
                return NULL;
            }
        }
        p++;
    }
    return p + 1;
}

static const char *read_number(const char *p)
{
    if (*p == '-')
        p++;
    if (*p == '0')
        p++;
    else if (*p >= '1' && *p <= '9')
        while (*p >= '0' && *p <= '9')
            p++;
    else
        return NULL;
    if (*p == '.') {
        p++;
        if (!(*p >= '0' && *p <= '9'))
            return NULL;
        while (*p >= '0' && *p <= '9')
            p++;
    }
    if (*p == 'e' || *p == 'E') {
        p++;
        if (*p == '+' || *p == '-')
            p++;
        if (!(*p >= '0' && *p <= '9'))
            return NULL;
        while (*p >= '0' && *p <= '9')
            p++;
    }
    return p;
}

static const char *read_list(const char *p, int depth, char close, bool keys)
{
    p = skip_space(p + 1);
    if (*p == close)
        return p + 1;
    for (;;) {
        if (keys) {
            p = read_string(p);
            if (p == NULL)
                return NULL;
            p = skip_space(p);
            if (*p++ != ':')
                return NULL;
        }
        p = read_value(p, depth + 1);
        if (p == NULL)
            return NULL;
        p = skip_space(p);
        if (*p == close)
            return p + 1;
        if (*p++ != ',')
            return NULL;
        p = skip_space(p);
    }
}

static const char *read_value(const char *p, int depth)
{
    if (depth > 64)
        return NULL;
    p = skip_space(p);
    switch (*p) {
    case '{': return read_list(p, depth, '}', true);
    case '[': return read_list(p, depth, ']', false);
    case '"': return read_string(p);
    case 't': return starts(p, "true") ? p + 4 : NULL;
    case 'f': return starts(p, "false") ? p + 5 : NULL;
    case 'n': return starts(p, "null") ? p + 4 : NULL;
    default:  return read_number(p);
    }
}

bool json_whole(const char *text)
{
    const char *end = read_value(text, 0);
    return end != NULL && *skip_space(end) == '\0';
}
