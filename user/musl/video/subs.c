/*
 * subs.c - subtitles as plain text: what the file's text tracks say
 * (FFmpeg decodes SRT, ASS/SSA, WebVTT and mov_text into ASS "Dialogue"
 * lines) and an external .srt beside the video, with the styling taken
 * out - the player draws every line the same way: white, outlined,
 * bottom centre (view.c).
 *
 * ENCODINGS: an .srt is read as UTF-8 when it is valid UTF-8 (a
 * byte-order mark is skipped), else as Latin-1 (ISO 8859-1, each byte
 * its own character) - Western files that are not UTF-8 are nearly
 * always that or Windows-1252, whose extra characters (curly quotes,
 * the euro) show as close neighbours. Tracks inside a file are UTF-8 by
 * their formats' rules.
 */
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "video.h"

#define SRT_MAX_BYTES (8u << 20)        /* a subtitle file larger than this is not one */

/* --------------------------------------------------------------- the list */

void sub_list_clear(struct sub_list *l)
{
    for (size_t i = 0; i < l->count; i++)
        free(l->items[i].text);
    free(l->items);
    memset(l, 0, sizeof *l);
}

bool sub_list_add(struct sub_list *l, double start, double end, const char *text)
{
    if (text == NULL || text[0] == '\0' || end <= start)
        return false;
    if (l->count == l->capacity) {
        size_t capacity = l->capacity ? l->capacity * 2 : 64;
        struct subtitle *items = realloc(l->items, capacity * sizeof *items);
        if (items == NULL)
            return false;
        l->items = items;
        l->capacity = capacity;
    }
    char *copy = strdup(text);
    if (copy == NULL)
        return false;
    /* Kept in order of start (subtitles nearly always come in order:
     * this only looks back past the few that don't). */
    size_t at = l->count;
    while (at > 0 && l->items[at - 1].start > start)
        at--;
    memmove(&l->items[at + 1], &l->items[at], (l->count - at) * sizeof *l->items);
    l->items[at] = (struct subtitle){ start, end, copy };
    l->count++;
    return true;
}

size_t sub_list_text_at(const struct sub_list *l, double t, char *out, size_t size)
{
    size_t used = 0;
    if (size == 0)
        return 0;
    out[0] = '\0';
    for (size_t i = 0; i < l->count && l->items[i].start <= t; i++) {
        const struct subtitle *s = &l->items[i];
        if (t >= s->end)
            continue;
        size_t n = strlen(s->text);
        if (used > 0 && used + 1 < size)
            out[used++] = '\n';
        if (used + n >= size)
            n = size - 1 - used;
        memcpy(out + used, s->text, n);
        used += n;
        out[used] = '\0';
    }
    return used;
}

/* ------------------------------------------------------------- encodings */

bool sub_utf8_valid(const char *s, size_t n)
{
    const unsigned char *p = (const unsigned char *)s, *end = p + n;
    while (p < end) {
        unsigned c = *p++;
        int more;
        if (c < 0x80)
            continue;
        else if (c >= 0xC2 && c <= 0xDF)
            more = 1;
        else if (c >= 0xE0 && c <= 0xEF)
            more = 2;
        else if (c >= 0xF0 && c <= 0xF4)
            more = 3;
        else
            return false;
        if (end - p < more)
            return false;
        for (int i = 0; i < more; i++)
            if ((p[i] & 0xC0) != 0x80)
                return false;
        p += more;
    }
    return true;
}

/* Latin-1 to UTF-8: a new string (each byte >= 0x80 becomes two). */
static char *latin1_to_utf8(const char *s, size_t n)
{
    char *out = malloc(n * 2 + 1);
    if (out == NULL)
        return NULL;
    size_t o = 0;
    for (size_t i = 0; i < n; i++) {
        unsigned char c = (unsigned char)s[i];
        if (c < 0x80) {
            out[o++] = (char)c;
        } else {
            out[o++] = (char)(0xC0 | c >> 6);
            out[o++] = (char)(0x80 | (c & 0x3F));
        }
    }
    out[o] = '\0';
    return out;
}

/* ---------------------------------------------------------- the styling */

/* Append text, taking out <tags> (SRT's <i>, <font color=...>) and
 * {overrides} ({\an8}, {\i1}); ASS's \N and \n are new lines, \h a space.
 * Leading and trailing blanks of each line, and empty lines, go. */
static void clean_text(const char *in, size_t n, bool ass_escapes, char *out, size_t size)
{
    size_t o = 0;
    if (size == 0)
        return;
    for (size_t i = 0; i < n && o + 1 < size; i++) {
        char c = in[i];
        if (c == '{') {
            const char *close = memchr(in + i, '}', n - i);
            if (close != NULL) {
                i = (size_t)(close - in);
                continue;
            }
        }
        if (c == '<') {
            /* Only things that look like tags: <i>, </i>, <b>, <u>, <font ...>, <c.x>. */
            const char *close = memchr(in + i, '>', n - i);
            if (close != NULL && close - (in + i) < 64 &&
                (in[i + 1] == '/' || (in[i + 1] >= 'a' && in[i + 1] <= 'z') ||
                 (in[i + 1] >= 'A' && in[i + 1] <= 'Z'))) {
                i = (size_t)(close - in);
                continue;
            }
        }
        if (ass_escapes && c == '\\' && i + 1 < n) {
            char next = in[i + 1];
            if (next == 'N' || next == 'n') {
                out[o++] = '\n';
                i++;
                continue;
            }
            if (next == 'h') {
                out[o++] = ' ';
                i++;
                continue;
            }
        }
        if (c == '\r')
            continue;
        out[o++] = c == '\t' ? ' ' : c;
    }
    out[o] = '\0';
    /* Tidy the lines: trim each, drop empty ones. */
    size_t w = 0;
    const char *line = out;
    while (*line != '\0') {
        const char *end = strchr(line, '\n');
        size_t len = end ? (size_t)(end - line) : strlen(line);
        const char *a = line, *b = line + len;
        while (a < b && (*a == ' '))
            a++;
        while (b > a && (b[-1] == ' '))
            b--;
        if (b > a) {
            if (w > 0)
                out[w++] = '\n';
            memmove(out + w, a, (size_t)(b - a));
            w += (size_t)(b - a);
        }
        line = end ? end + 1 : line + len;
    }
    out[w] = '\0';
}

void sub_plain_text(const char *ass, bool is_ass, char *out, size_t size)
{
    if (size == 0)
        return;
    out[0] = '\0';
    if (ass == NULL)
        return;
    const char *text = ass;
    if (is_ass) {
        /* "ReadOrder,Layer,Style,Name,MarginL,MarginR,MarginV,Effect,Text":
         * the text is after the eighth comma (it may hold commas itself).
         * An old-style "Dialogue: ..." line has one field fewer and the
         * prefix; both are handled. */
        int fields = 8;
        if (strncmp(text, "Dialogue:", 9) == 0) {
            text += 9;
            fields = 9;
        }
        for (int i = 0; i < fields && text != NULL; i++) {
            text = strchr(text, ',');
            if (text != NULL)
                text++;
        }
        if (text == NULL)
            return;
    }
    clean_text(text, strlen(text), true, out, size);
}

/* ------------------------------------------------------------------ SRT */

/* "00:01:02,345" (or with '.') to seconds; false if it isn't one. */
static bool srt_time(const char **p, double *out)
{
    unsigned h, m, s, ms = 0;
    int n = 0;
    if (sscanf(*p, "%u:%u:%u%n", &h, &m, &s, &n) != 3)
        return false;
    const char *q = *p + n;
    if (*q == ',' || *q == '.') {
        q++;
        unsigned frac = 0, digits = 0;
        while (*q >= '0' && *q <= '9' && digits < 9) {
            frac = frac * 10 + (unsigned)(*q++ - '0');
            digits++;
        }
        while (digits < 3) {
            frac *= 10;
            digits++;
        }
        while (digits > 3) {
            frac /= 10;
            digits--;
        }
        ms = frac;
    }
    if (m > 59 || s > 59)
        return false;
    *out = h * 3600.0 + m * 60.0 + s + ms / 1000.0;
    *p = q;
    return true;
}

long sub_parse_srt(struct sub_list *l, const char *data, size_t size, bool *latin1)
{
    char *owned = NULL;
    if (size >= 3 && memcmp(data, "\xEF\xBB\xBF", 3) == 0) {
        data += 3;
        size -= 3;
    }
    bool is_latin1 = !sub_utf8_valid(data, size);
    if (latin1 != NULL)
        *latin1 = is_latin1;
    owned = is_latin1 ? latin1_to_utf8(data, size) : malloc(size + 1);
    if (owned == NULL)
        return -1;
    if (!is_latin1) {
        memcpy(owned, data, size);
        owned[size] = '\0';
    }
    long added = 0;
    char *text = malloc(VIDEO_TEXT_MAX * 2);
    char *clean = malloc(VIDEO_TEXT_MAX);
    if (text == NULL || clean == NULL) {
        free(owned);
        free(text);
        free(clean);
        return -1;
    }
    /* Line by line: a cue is a line with "-->", then text up to an empty
     * line (the number line before it, if any, is ignored). */
    char *p = owned;
    while (*p != '\0') {
        char *eol = strchr(p, '\n');
        char *next = eol ? eol + 1 : p + strlen(p);
        if (eol)
            *eol = '\0';
        char *arrow = strstr(p, "-->");
        double start, end;
        const char *a = p;
        while (*a == ' ')
            a++;
        const char *b = arrow ? arrow + 3 : NULL;
        while (b && *b == ' ')
            b++;
        if (arrow != NULL && srt_time(&a, &start) && srt_time(&b, &end)) {
            size_t used = 0;
            p = next;
            while (*p != '\0') {
                eol = strchr(p, '\n');
                next = eol ? eol + 1 : p + strlen(p);
                if (eol)
                    *eol = '\0';
                size_t len = strlen(p);
                if (len > 0 && p[len - 1] == '\r')
                    p[--len] = '\0';
                if (len == 0) {
                    p = next;
                    break;
                }
                if (used > 0 && used + 1 < VIDEO_TEXT_MAX * 2)
                    text[used++] = '\n';
                if (used + len >= VIDEO_TEXT_MAX * 2)
                    len = VIDEO_TEXT_MAX * 2 - 1 - used;
                memcpy(text + used, p, len);
                used += len;
                p = next;
            }
            text[used] = '\0';
            clean_text(text, used, false, clean, VIDEO_TEXT_MAX);
            if (sub_list_add(l, start, end, clean))
                added++;
            continue;
        }
        p = next;
    }
    free(text);
    free(clean);
    free(owned);
    return added;
}

long sub_load_srt(struct sub_list *l, const char *path, bool *latin1)
{
    FILE *f = fopen(path, "rb");
    if (f == NULL)
        return -1;
    char *data = NULL;
    size_t size = 0, cap = 0;
    for (;;) {
        if (size == cap) {
            cap = cap ? cap * 2 : 64 * 1024;
            if (cap > SRT_MAX_BYTES) {
                free(data);
                fclose(f);
                return -1;
            }
            char *bigger = realloc(data, cap);
            if (bigger == NULL) {
                free(data);
                fclose(f);
                return -1;
            }
            data = bigger;
        }
        size_t got = fread(data + size, 1, cap - size, f);
        if (got == 0)
            break;
        size += got;
    }
    fclose(f);
    long n = sub_parse_srt(l, data != NULL ? data : "", size, latin1);
    free(data);
    return n;
}

bool sub_sidecar_path(const char *video, char *out, size_t size)
{
    const char *slash = strrchr(video, '/');
    const char *dot = strrchr(video, '.');
    size_t stem = dot != NULL && (slash == NULL || dot > slash + 1) ? (size_t)(dot - video)
                                                                  : strlen(video);
    if (stem + 5 > size)
        return false;
    memcpy(out, video, stem);
    memcpy(out + stem, ".srt", 5);
    return strcmp(out, video) != 0;
}
