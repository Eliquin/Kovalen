/*
 * tags.c - who sang it: the tags in sound files, and the probe that
 * gathers everything the library keeps about a file.
 *
 * ID3v2 (MP3, sometimes WAV and FLAC) is a list of frames, each a
 * four-letter name ("TIT2" title, "TPE1" artist...), a size and flags.
 * Three versions are in use:
 *   2.2  three-letter names ("TT2"), three-byte sizes
 *   2.3  plain 32-bit sizes; "unsynchronisation" may be applied to the
 *        whole tag (every 0xFF 00 means 0xFF, so no false frame sync)
 *   2.4  "syncsafe" sizes (7 bits per byte), unsynchronisation per frame
 * Text frames start with an encoding byte: 0 Latin-1, 1 UTF-16 with a
 * byte order mark, 2 UTF-16 big endian, 3 UTF-8. We turn all of it into
 * UTF-8.
 *
 * ID3v1 is the old fixed block of 128 bytes at the very end ("TAG",
 * then 30-byte fields); we use it only for what v2 didn't say.
 *
 * FLAC carries "Vorbis comments" (TITLE=..., ARTIST=..., UTF-8) and its
 * own PICTURE block; WAV a LIST/INFO chunk (INAM, IART...) or an "id3 "
 * chunk with an ID3v2 tag inside.
 *
 * COVERS: Music can show a picture only if it is a BMP (the one image
 * format LearnOS decodes). We remember where it is in the file and load
 * it when it is needed; any other picture gets a tile with initials.
 */
#include "core.h"

/* ------------------------------------------------------------- text -- */

/* Append code point c as UTF-8 to out (at *at, size). False if full. */
static bool put_utf8(char *out, size_t size, size_t *at, uint32_t c)
{
    char b[4];
    size_t n;
    if (c < 0x80) {
        b[0] = (char)c;
        n = 1;
    } else if (c < 0x800) {
        b[0] = (char)(0xC0 | c >> 6);
        b[1] = (char)(0x80 | (c & 0x3F));
        n = 2;
    } else if (c < 0x10000) {
        b[0] = (char)(0xE0 | c >> 12);
        b[1] = (char)(0x80 | ((c >> 6) & 0x3F));
        b[2] = (char)(0x80 | (c & 0x3F));
        n = 3;
    } else {
        b[0] = (char)(0xF0 | c >> 18);
        b[1] = (char)(0x80 | ((c >> 12) & 0x3F));
        b[2] = (char)(0x80 | ((c >> 6) & 0x3F));
        b[3] = (char)(0x80 | (c & 0x3F));
        n = 4;
    }
    if (*at + n >= size)
        return false;                   /* never cut a character in half */
    memcpy(out + *at, b, n);
    *at += n;
    return true;
}

/* The length of a valid UTF-8 sequence at p (n bytes left), 0 if invalid. */
static size_t utf8_valid(const uint8_t *p, size_t n, uint32_t *c)
{
    if (p[0] < 0x80) {
        *c = p[0];
        return 1;
    }
    size_t len = p[0] >= 0xF0 && p[0] < 0xF5 ? 4 : p[0] >= 0xE0 ? 3 : p[0] >= 0xC2 && p[0] < 0xE0 ? 2 : 0;
    if (p[0] >= 0xF5)
        len = 0;
    if (len == 0 || len > n)
        return 0;
    uint32_t v = p[0] & (0x7F >> len);
    for (size_t i = 1; i < len; i++) {
        if ((p[i] & 0xC0) != 0x80)
            return 0;
        v = v << 6 | (p[i] & 0x3F);
    }
    if ((len == 3 && v < 0x800) || (len == 4 && (v < 0x10000 || v > 0x10FFFF)) ||
        (v >= 0xD800 && v <= 0xDFFF))
        return 0;
    *c = v;
    return len;
}

void text_to_utf8(int encoding, const uint8_t *p, size_t n, char *out, size_t size)
{
    size_t at = 0;
    if (size == 0)
        return;
    if (encoding == 1 || encoding == 2) {
        bool big = encoding == 2;
        size_t i = 0;
        if (n >= 2 && p[0] == 0xFF && p[1] == 0xFE) {
            big = false;
            i = 2;
        } else if (n >= 2 && p[0] == 0xFE && p[1] == 0xFF) {
            big = true;
            i = 2;
        }
        for (; i + 1 < n; i += 2) {
            uint32_t u = big ? be16(p + i) : le16(p + i);
            if (u == 0)
                break;
            if (u >= 0xD800 && u < 0xDC00 && i + 3 < n) {
                uint32_t lo = big ? be16(p + i + 2) : le16(p + i + 2);
                if (lo >= 0xDC00 && lo < 0xE000) {
                    u = 0x10000 + ((u - 0xD800) << 10) + (lo - 0xDC00);
                    i += 2;
                } else {
                    u = '?';
                }
            } else if (u >= 0xD800 && u < 0xE000) {
                u = '?';
            }
            if (u < 0x20)
                u = ' ';
            if (u == ' ' && at == 0)
                continue;                   /* leading spaces: trimmed */
            if (!put_utf8(out, size, &at, u))
                break;
        }
    } else {
        for (size_t i = 0; i < n && p[i] != 0;) {
            uint32_t c = p[i];
            size_t len = 1;
            if (encoding == 3 || encoding == -1) {
                /* UTF-8 (or "UTF-8 if it is valid"): a bad byte is taken
                 * as Latin-1, which is what such a byte usually was. */
                size_t v = utf8_valid(p + i, n - i, &c);
                if (v == 0)
                    c = p[i];
                else
                    len = v;
            }
            if (c < 0x20)
                c = ' ';
            i += len;
            if (c == ' ' && at == 0)
                continue;                   /* leading spaces: trimmed */
            if (!put_utf8(out, size, &at, c))
                break;
        }
    }
    out[at] = '\0';
    /* Trim spaces at both ends. */
    while (at > 0 && out[at - 1] == ' ')
        out[--at] = '\0';
    size_t lead = 0;
    while (out[lead] == ' ')
        lead++;
    if (lead > 0)
        memmove(out, out + lead, at - lead + 1);
}

static bool is_alnum_byte(unsigned char c)
{
    return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c >= 0x80;
}

void tags_initials(const char *text, char out[8])
{
    size_t at = 0;
    int words = 0;
    const unsigned char *p = (const unsigned char *)text;
    while (*p && words < 2) {
        while (*p && !is_alnum_byte(*p))
            p++;
        if (!*p)
            break;
        /* The first character of the word (a whole UTF-8 sequence). */
        uint32_t c;
        size_t len = utf8_valid(p, strlen((const char *)p), &c);
        if (len == 0)
            len = 1;
        if (len == 1) {
            char ch = (char)*p;
            if (ch >= 'a' && ch <= 'z')
                ch = (char)(ch - 'a' + 'A');
            out[at++] = ch;
        } else if (at + len < 8) {
            memcpy(out + at, p, len);
            at += len;
        }
        words++;
        while (*p && is_alnum_byte(*p))
            p++;
    }
    if (at == 0)
        out[at++] = '?';
    out[at] = '\0';
}

/* ------------------------------------------------------------ fields -- */

static void set_text(char *field, size_t size, const char *value)
{
    if (field[0] == '\0' && value[0] != '\0')
        strlcpy(field, value, size);
}

/* "3", "3/12", "03 of 12": the number, and the total after a slash. */
static void parse_number_pair(const char *s, uint16_t *number, uint16_t *total)
{
    uint32_t n = 0, t = 0;
    while (*s == ' ')
        s++;
    while (*s >= '0' && *s <= '9' && n < 100000)
        n = n * 10 + (uint32_t)(*s++ - '0');
    while (*s == ' ')
        s++;
    if (*s == '/') {
        s++;
        while (*s >= '0' && *s <= '9' && t < 100000)
            t = t * 10 + (uint32_t)(*s++ - '0');
    }
    if (number != NULL && *number == 0 && n > 0 && n < 10000)
        *number = (uint16_t)n;
    if (total != NULL && *total == 0 && t > 0 && t < 10000)
        *total = (uint16_t)t;
}

/* The first four digits in a row: "2004", "2004-05-01", "(c) 1999". */
static void parse_year(const char *s, uint16_t *year)
{
    for (; *s; s++) {
        if (s[0] >= '0' && s[0] <= '9' && s[1] >= '0' && s[1] <= '9' &&
            s[2] >= '0' && s[2] <= '9' && s[3] >= '0' && s[3] <= '9') {
            uint32_t y = (uint32_t)(s[0] - '0') * 1000 + (uint32_t)(s[1] - '0') * 100 +
                         (uint32_t)(s[2] - '0') * 10 + (uint32_t)(s[3] - '0');
            if (*year == 0 && y >= 1000)
                *year = (uint16_t)y;
            return;
        }
    }
}

/* The ID3v1 genres (the numbers ID3v2's TCON may still refer to). */
static const char *const v1_genres[] = {
    "Blues", "Classic Rock", "Country", "Dance", "Disco", "Funk", "Grunge", "Hip-Hop",
    "Jazz", "Metal", "New Age", "Oldies", "Other", "Pop", "R&B", "Rap", "Reggae", "Rock",
    "Techno", "Industrial", "Alternative", "Ska", "Death Metal", "Pranks", "Soundtrack",
    "Euro-Techno", "Ambient", "Trip-Hop", "Vocal", "Jazz+Funk", "Fusion", "Trance",
    "Classical", "Instrumental", "Acid", "House", "Game", "Sound Clip", "Gospel", "Noise",
    "Alternative Rock", "Bass", "Soul", "Punk", "Space", "Meditative", "Instrumental Pop",
    "Instrumental Rock", "Ethnic", "Gothic", "Darkwave", "Techno-Industrial", "Electronic",
    "Pop-Folk", "Eurodance", "Dream", "Southern Rock", "Comedy", "Cult", "Gangsta",
    "Top 40", "Christian Rap", "Pop/Funk", "Jungle", "Native American", "Cabaret",
    "New Wave", "Psychedelic", "Rave", "Showtunes", "Trailer", "Lo-Fi", "Tribal",
    "Acid Punk", "Acid Jazz", "Polka", "Retro", "Musical", "Rock & Roll", "Hard Rock",
};
#define V1_GENRES (sizeof v1_genres / sizeof v1_genres[0])

/* TCON: "Rock", "17", "(17)", "(17)Rock" (the text wins). */
static void set_genre(struct tags *t, const char *s)
{
    const char *p = s;
    bool paren = *p == '(';
    if (paren)
        p++;
    uint32_t n = 0;
    const char *digits = p;
    while (*p >= '0' && *p <= '9' && n < 1000)
        n = n * 10 + (uint32_t)(*p++ - '0');
    bool numeric = p > digits && (paren ? *p == ')' : *p == '\0');
    if (numeric) {
        const char *rest = paren ? p + 1 : p;
        if (*rest != '\0')
            set_text(t->genre, sizeof t->genre, rest);
        else if (n < V1_GENRES)
            set_text(t->genre, sizeof t->genre, v1_genres[n]);
        return;
    }
    set_text(t->genre, sizeof t->genre, s);
}

/* --------------------------------------------------------------- ID3v2 -- */

/* A text frame's value (only the first of v2.4's NUL-separated list). */
static void id3_text(const uint8_t *data, size_t size, char *out, size_t out_size)
{
    out[0] = '\0';
    if (size < 1)
        return;
    int encoding = data[0] <= 3 ? data[0] : 0;
    text_to_utf8(encoding, data + 1, size - 1, out, out_size);
}

/* What a frame (named by its v2.3/2.4 id) means. */
static void id3_frame(struct tags *t, const char *id, const uint8_t *data, size_t size)
{
    char text[TAG_TEXT_MAX];
    if (id[0] != 'T' || strcmp(id, "TXXX") == 0)
        return;
    id3_text(data, size, text, sizeof text);
    if (text[0] == '\0')
        return;
    if (strcmp(id, "TIT2") == 0)
        set_text(t->title, sizeof t->title, text);
    else if (strcmp(id, "TPE1") == 0)
        set_text(t->artist, sizeof t->artist, text);
    else if (strcmp(id, "TALB") == 0)
        set_text(t->album, sizeof t->album, text);
    else if (strcmp(id, "TPE2") == 0)
        set_text(t->album_artist, sizeof t->album_artist, text);
    else if (strcmp(id, "TCON") == 0)
        set_genre(t, text);
    else if (strcmp(id, "TRCK") == 0)
        parse_number_pair(text, &t->track, &t->track_total);
    else if (strcmp(id, "TPOS") == 0)
        parse_number_pair(text, &t->disc, NULL);
    else if (strcmp(id, "TYER") == 0 || strcmp(id, "TDRC") == 0 || strcmp(id, "TDOR") == 0 ||
             strcmp(id, "TORY") == 0)
        parse_year(text, &t->year);
}

/* v2.2's three-letter names, as their v2.3 equivalents. */
static const char *id3_v22_name(const char *id)
{
    static const char *const map[][2] = {
        { "TT2", "TIT2" }, { "TP1", "TPE1" }, { "TAL", "TALB" }, { "TP2", "TPE2" },
        { "TCO", "TCON" }, { "TRK", "TRCK" }, { "TPA", "TPOS" }, { "TYE", "TYER" },
        { "TOR", "TORY" },
    };
    for (size_t i = 0; i < sizeof map / sizeof map[0]; i++)
        if (strcmp(id, map[i][0]) == 0)
            return map[i][1];
    return "";
}

/* Undo unsynchronisation in place (FF 00 -> FF); returns the new size. */
static size_t unsync(uint8_t *p, size_t n)
{
    size_t o = 0;
    for (size_t i = 0; i < n; i++) {
        p[o++] = p[i];
        if (p[i] == 0xFF && i + 1 < n && p[i + 1] == 0x00)
            i++;
    }
    return o;
}

/* An attached picture (APIC, v2.2 PIC): remember it if it is a BMP.
 * `head` is the start of the frame's data (at least what is there of
 * the first 256 bytes), at file offset `offset`, `size` bytes in all. */
static void id3_picture(struct tags *t, const uint8_t *head, size_t have, size_t size,
                        uint64_t offset, bool v22)
{
    if (have < 4 || t->cover_size != 0)
        return;
    int encoding = head[0];
    size_t i = 1;
    bool bmp;
    if (v22) {
        bmp = (head[1] == 'B' || head[1] == 'b') && (head[2] == 'M' || head[2] == 'm') &&
              (head[3] == 'P' || head[3] == 'p');
        i = 4;
    } else {
        const char *mime = (const char *)head + 1;
        size_t len = strnlen(mime, have - 1);
        if (len == have - 1)
            return;
        bmp = len == 9 && (memcmp(mime, "image/bmp", 9) == 0 || memcmp(mime, "image/BMP", 9) == 0);
        bmp = bmp || (len == 3 && memcmp(mime, "BMP", 3) == 0);
        i = 1 + len + 1;
    }
    i++;                                    /* the picture type */
    /* The description, ending in a NUL of its encoding. */
    if (encoding == 1 || encoding == 2) {
        while (i + 1 < have && (head[i] | head[i + 1]) != 0)
            i += 2;
        i += 2;
    } else {
        while (i < have && head[i] != 0)
            i++;
        i++;
    }
    if (i + 2 > have || i >= size)
        return;
    if (head[i] == 'B' && head[i + 1] == 'M')
        bmp = true;                         /* trust the bytes over the type */
    else
        bmp = false;
    if (bmp && size - i < 64 * 1024 * 1024) {
        t->cover_offset = offset + i;
        t->cover_size = (uint32_t)(size - i);
    }
}

/* Do these four bytes look like a frame name ("TIT2")? */
static bool frame_name_ok(const uint8_t *p, int len)
{
    for (int i = 0; i < len; i++)
        if (!((p[i] >= 'A' && p[i] <= 'Z') || (p[i] >= '0' && p[i] <= '9')))
            return false;
    return true;
}

#define ID3_WHOLE_MAX   (4u << 20)      /* an unsynchronised tag read whole */
#define ID3_TEXT_MAX    4096u

bool tags_parse_id3v2(struct mreader *r, struct tags *t)
{
    uint64_t start = mr_tell(r);
    uint8_t h[10];
    if (mr_read(r, h, 10) != 10 || memcmp(h, "ID3", 3) != 0 || h[3] < 2 || h[3] > 4 ||
        ((h[6] | h[7] | h[8] | h[9]) & 0x80)) {
        mr_seek(r, start);
        return false;
    }
    int version = h[3];
    uint32_t flags = h[5];
    uint64_t size = (uint64_t)h[6] << 21 | (uint64_t)h[7] << 14 | (uint64_t)h[8] << 7 | h[9];
    uint64_t end = start + 10 + size;
    if (end > r->size)
        end = r->size;

    /* A whole-tag unsynchronised tag (2.2/2.3): read it all and undo it.
     * Picture offsets then don't match the file, so no cover from it. */
    struct mreader whole;
    struct mreader *in = r;
    uint8_t *buffer = NULL;
    bool no_cover = false;
    if ((flags & 0x80) && version < 4) {
        if (size > ID3_WHOLE_MAX) {
            mr_seek(r, start);
            return false;
        }
        buffer = malloc((size_t)size + 1);
        if (buffer == NULL) {
            mr_seek(r, start);
            return false;
        }
        size_t got = mr_read(r, buffer, (size_t)size);
        got = unsync(buffer, got);
        mr_open_memory(&whole, buffer, got);
        in = &whole;
        end = got;
        no_cover = true;
    }
    /* An extended header: skip it. */
    if (version >= 3 && (flags & 0x40)) {
        uint8_t e[4];
        if (mr_read(in, e, 4) == 4) {
            uint64_t ext = version == 4 ? ((uint64_t)(e[0] & 0x7F) << 21 | (uint64_t)(e[1] & 0x7F) << 14 |
                                           (uint64_t)(e[2] & 0x7F) << 7 | (e[3] & 0x7F)) - 4
                                        : be32(e);
            if (ext < size)
                mr_skip(in, ext);
        }
    }

    uint8_t *text = malloc(ID3_TEXT_MAX);
    int frames = 0;
    while (text != NULL && frames++ < 4096) {
        int header_len = version == 2 ? 6 : 10, id_len = version == 2 ? 3 : 4;
        uint64_t here = mr_tell(in);
        if (here + (uint64_t)header_len > end)
            break;
        uint8_t fh[10];
        if (mr_read(in, fh, (size_t)header_len) != (size_t)header_len)
            break;
        if (fh[0] == 0 || !frame_name_ok(fh, id_len))
            break;                                      /* padding */
        char id[5] = { 0 };
        memcpy(id, fh, (size_t)id_len);
        uint64_t fsize;
        uint32_t fflags = 0;
        if (version == 2) {
            fsize = be24(fh + 3);
        } else if (version == 3) {
            fsize = be32(fh + 4);
            fflags = be16(fh + 8);
        } else {
            fsize = (uint64_t)(fh[4] & 0x7F) << 21 | (uint64_t)(fh[5] & 0x7F) << 14 |
                    (uint64_t)(fh[6] & 0x7F) << 7 | (fh[7] & 0x7F);
            fflags = be16(fh + 8);
            /* Some writers put plain sizes in 2.4 tags: if the syncsafe
             * size doesn't lead to another frame and the plain one does,
             * believe the plain one. */
            uint32_t plain = be32(fh + 4);
            if (plain != fsize && (fh[4] | fh[5] | fh[6] | fh[7]) != 0) {
                uint64_t data_at = mr_tell(in);
                size_t got;
                bool syncsafe_ok = true, plain_ok = false;
                mr_seek(in, data_at + fsize);
                const uint8_t *q = mr_peek(in, 4, &got);
                if (data_at + fsize < end && got == 4 && q[0] != 0 && !frame_name_ok(q, 4))
                    syncsafe_ok = false;
                mr_seek(in, data_at + plain);
                q = mr_peek(in, 4, &got);
                if (data_at + plain <= end && (got < 4 || q[0] == 0 || frame_name_ok(q, 4)))
                    plain_ok = true;
                if (!syncsafe_ok && plain_ok)
                    fsize = plain;
                mr_seek(in, data_at);
            }
        }
        uint64_t data_at = mr_tell(in);
        if (data_at + fsize > end || fsize == 0) {
            if (fsize == 0)
                continue;
            break;
        }
        uint64_t next = data_at + fsize;
        const char *name = version == 2 ? id3_v22_name(id) : id;
        bool picture = version == 2 ? strcmp(id, "PIC") == 0 : strcmp(id, "APIC") == 0;
        /* Flags that change the data. */
        bool skip = false, frame_unsync = false;
        uint64_t extra = 0;
        if (version == 3) {
            skip = (fflags & 0x00C0) != 0;              /* compressed, encrypted */
            if (fflags & 0x0020)
                extra++;                                /* group id */
        } else if (version == 4) {
            skip = (fflags & 0x000C) != 0;
            if (fflags & 0x0040)
                extra++;
            if (fflags & 0x0001)
                extra += 4;                             /* data length */
            frame_unsync = (fflags & 0x0002) != 0 || (flags & 0x80);
        }
        if (!skip && extra < fsize) {
            mr_skip(in, extra);
            size_t len = (size_t)(fsize - extra);
            if (picture) {
                if (!no_cover && !frame_unsync) {
                    uint8_t head[256];
                    size_t have = mr_read(in, head, len < sizeof head ? len : sizeof head);
                    id3_picture(t, head, have, len, data_at + extra, version == 2);
                }
            } else if (name[0] == 'T' && len <= ID3_TEXT_MAX) {
                size_t got = mr_read(in, text, len);
                if (frame_unsync)
                    got = unsync(text, got);
                id3_frame(t, name, text, got);
            }
        }
        mr_seek(in, next);
    }
    free(text);
    free(buffer);
    mr_seek(r, start + 10 + size + ((flags & 0x10) ? 10 : 0));
    return true;
}

/* --------------------------------------------------------------- ID3v1 -- */

bool tags_parse_id3v1(const uint8_t b[128], struct tags *t)
{
    if (memcmp(b, "TAG", 3) != 0)
        return false;
    char text[TAG_TEXT_MAX];
    text_to_utf8(-1, b + 3, 30, text, sizeof text);
    set_text(t->title, sizeof t->title, text);
    text_to_utf8(-1, b + 33, 30, text, sizeof text);
    set_text(t->artist, sizeof t->artist, text);
    text_to_utf8(-1, b + 63, 30, text, sizeof text);
    set_text(t->album, sizeof t->album, text);
    text_to_utf8(0, b + 93, 4, text, sizeof text);
    parse_year(text, &t->year);
    if (b[125] == 0 && b[126] != 0 && t->track == 0)
        t->track = b[126];                              /* ID3v1.1 */
    if (b[127] < V1_GENRES)
        set_text(t->genre, sizeof t->genre, v1_genres[b[127]]);
    return true;
}

/* ------------------------------------------------------ Vorbis comments -- */

/* Is the comment `key=...` (len bytes) about `name` (case ignored)? */
static bool key_is(const uint8_t *p, size_t len, const char *name, size_t *value_at)
{
    size_t n = strlen(name);
    if (len <= n || p[n] != '=')
        return false;
    for (size_t i = 0; i < n; i++) {
        char c = (char)p[i];
        if (c >= 'a' && c <= 'z')
            c = (char)(c - 'a' + 'A');
        if (c != name[i])
            return false;
    }
    *value_at = n + 1;
    return true;
}

void tags_parse_vorbis(const uint8_t *data, size_t size, struct tags *t)
{
    if (size < 8)
        return;
    uint64_t vendor = le32(data);
    if (vendor > size - 8)
        return;
    size_t at = 4 + (size_t)vendor;
    uint32_t count = le32(data + at);
    at += 4;
    char text[TAG_TEXT_MAX];
    for (uint32_t i = 0; i < count && at + 4 <= size; i++) {
        uint64_t len = le32(data + at);
        at += 4;
        if (len > size - at)
            break;
        const uint8_t *c = data + at;
        size_t v;
        at += (size_t)len;
        #define VALUE() text_to_utf8(3, c + v, (size_t)len - v, text, sizeof text)
        if (key_is(c, len, "TITLE", &v)) {
            VALUE();
            set_text(t->title, sizeof t->title, text);
        } else if (key_is(c, len, "ARTIST", &v)) {
            VALUE();
            set_text(t->artist, sizeof t->artist, text);
        } else if (key_is(c, len, "ALBUM", &v)) {
            VALUE();
            set_text(t->album, sizeof t->album, text);
        } else if (key_is(c, len, "ALBUMARTIST", &v) || key_is(c, len, "ALBUM ARTIST", &v)) {
            VALUE();
            set_text(t->album_artist, sizeof t->album_artist, text);
        } else if (key_is(c, len, "GENRE", &v)) {
            VALUE();
            set_text(t->genre, sizeof t->genre, text);
        } else if (key_is(c, len, "TRACKNUMBER", &v)) {
            VALUE();
            parse_number_pair(text, &t->track, &t->track_total);
        } else if (key_is(c, len, "TRACKTOTAL", &v) || key_is(c, len, "TOTALTRACKS", &v)) {
            VALUE();
            parse_number_pair(text, &t->track_total, NULL);
        } else if (key_is(c, len, "DISCNUMBER", &v)) {
            VALUE();
            parse_number_pair(text, &t->disc, NULL);
        } else if (key_is(c, len, "DATE", &v) || key_is(c, len, "YEAR", &v)) {
            VALUE();
            parse_year(text, &t->year);
        }
        #undef VALUE
    }
}

/* ------------------------------------------------------------ RIFF INFO -- */

void tags_parse_riff_info(const uint8_t *data, size_t size, struct tags *t)
{
    char text[TAG_TEXT_MAX];
    size_t at = 0;
    while (at + 8 <= size) {
        const uint8_t *c = data + at;
        uint64_t len = le32(c + 4);
        if (len > size - at - 8)
            len = size - at - 8;
        /* Usually Latin-1 or UTF-8: take UTF-8 when it is valid. */
        text_to_utf8(-1, c + 8, (size_t)len, text, sizeof text);
        if (memcmp(c, "INAM", 4) == 0)
            set_text(t->title, sizeof t->title, text);
        else if (memcmp(c, "IART", 4) == 0)
            set_text(t->artist, sizeof t->artist, text);
        else if (memcmp(c, "IPRD", 4) == 0)
            set_text(t->album, sizeof t->album, text);
        else if (memcmp(c, "IGNR", 4) == 0)
            set_text(t->genre, sizeof t->genre, text);
        else if (memcmp(c, "ICRD", 4) == 0)
            parse_year(text, &t->year);
        else if (memcmp(c, "ITRK", 4) == 0 || memcmp(c, "IPRT", 4) == 0)
            parse_number_pair(text, &t->track, &t->track_total);
        at += 8 + (size_t)len + (len & 1);
    }
}

/* ---------------------------------------------------------------- probe -- */

#define BLOCK_READ_MAX  (1u << 20)      /* a comment block we read whole   */

/* A FLAC PICTURE block (at file offset `offset`): a BMP cover? */
static void flac_picture(struct mreader *r, uint64_t offset, uint32_t size, struct tags *t)
{
    if (t->cover_size != 0 || size < 32)
        return;
    mr_seek(r, offset);
    uint8_t b[8];
    if (mr_read(r, b, 8) != 8)
        return;
    uint32_t mime_len = be32(b + 4);
    if (mime_len > size - 32 || !mr_skip(r, mime_len))
        return;
    if (mr_read(r, b, 4) != 4)
        return;
    uint32_t desc_len = be32(b);
    if (desc_len > size - 32 - mime_len || !mr_skip(r, (uint64_t)desc_len + 16))
        return;
    if (mr_read(r, b, 4) != 4)
        return;
    uint32_t len = be32(b);
    uint64_t at = mr_tell(r);
    if (len < 2 || at + len > offset + size)
        return;
    if (mr_read(r, b, 2) == 2 && b[0] == 'B' && b[1] == 'M') {
        t->cover_offset = at;
        t->cover_size = len;
    }
}

/* Read `size` bytes at the reader into a new block (NULL if too big). */
static uint8_t *read_block(struct mreader *r, uint64_t size)
{
    if (size > BLOCK_READ_MAX)
        return NULL;
    uint8_t *b = malloc((size_t)size + 1);
    if (b != NULL && mr_read(r, b, (size_t)size) != size) {
        free(b);
        b = NULL;
    }
    return b;
}

static void probe_flac_tags(struct mreader *r, struct tags *t)
{
    size_t got;
    const uint8_t *p = mr_peek(r, 4, &got);
    if (got < 4 || memcmp(p, "fLaC", 4) != 0)
        return;
    mr_skip(r, 4);
    for (int blocks = 0; blocks < 256; blocks++) {
        uint8_t h[4];
        if (mr_read(r, h, 4) != 4)
            return;
        uint32_t type = h[0] & 0x7F, size = be24(h + 1);
        uint64_t next = mr_tell(r) + size;
        if (type == 4) {
            uint8_t *b = read_block(r, size);
            if (b != NULL)
                tags_parse_vorbis(b, size, t);
            free(b);
        } else if (type == 6) {
            flac_picture(r, mr_tell(r), size, t);
        }
        if ((h[0] & 0x80) || !mr_seek(r, next))
            return;
    }
}

static void probe_wav_tags(struct mreader *r, struct tags *t)
{
    mr_seek(r, 12);
    for (int chunks = 0; chunks < 256; chunks++) {
        uint8_t h[12];
        if (mr_read(r, h, 8) != 8)
            return;
        uint32_t size = le32(h + 4);
        uint64_t next = mr_tell(r) + size + (size & 1);
        if (memcmp(h, "LIST", 4) == 0 && size >= 4) {
            if (mr_read(r, h + 8, 4) == 4 && memcmp(h + 8, "INFO", 4) == 0) {
                uint8_t *b = read_block(r, size - 4);
                if (b != NULL)
                    tags_parse_riff_info(b, size - 4, t);
                free(b);
            }
        } else if (memcmp(h, "id3 ", 4) == 0 || memcmp(h, "ID3 ", 4) == 0) {
            tags_parse_id3v2(r, t);
        }
        if (!mr_seek(r, next))
            return;
    }
}

int probe_reader(struct mreader *r, const char *name, struct track_meta *out)
{
    memset(out, 0, sizeof *out);
    out->file_size = r->size;
    enum audio_format f = format_detect(r, name);
    out->info.format = f;
    const struct decoder_ops *ops = f == FMT_WAV ? &wav_decoder : f == FMT_FLAC ? &flac_decoder
                                  : f == FMT_MP3 ? &mp3_decoder : NULL;
    if (ops == NULL) {
        out->error = f == FMT_UNKNOWN ? DEC_ERR_FORMAT : DEC_ERR_UNSUPPORTED;
    } else {
        struct decoder *d;
        mr_seek(r, 0);
        int err = ops->open(&d, r, &out->info);
        out->info.format = f;
        if (err < 0)
            out->error = err;
        else
            ops->close(d);
    }
    if (out->info.rate > 0)
        out->duration_ms = (uint32_t)(out->info.frames * 1000 / out->info.rate);

    /* The tags: whatever the format, an ID3v2 tag in front counts. */
    struct tags *t = &out->tags;
    mr_seek(r, 0);
    if (id3v2_size(r) > 0)
        tags_parse_id3v2(r, t);
    if (f == FMT_FLAC) {
        mr_seek(r, 0);
        uint64_t tag = id3v2_size(r);
        mr_seek(r, tag);
        probe_flac_tags(r, t);
    } else if (f == FMT_WAV || f == FMT_WAV_OTHER) {
        probe_wav_tags(r, t);
    }
    if ((f == FMT_MP3 || f == FMT_MP2 || f == FMT_AAC || f == FMT_UNKNOWN) && r->size >= 128) {
        uint8_t b[128];
        mr_seek(r, r->size - 128);
        if (mr_read(r, b, 128) == 128)
            tags_parse_id3v1(b, t);
    }
    mr_seek(r, 0);
    return out->error;
}

int probe_file(const char *path, struct track_meta *out)
{
    struct mreader r;
    int err = mr_open_file(&r, path);
    if (err < 0) {
        memset(out, 0, sizeof *out);
        out->error = err;
        return err;
    }
    struct file_info fi = { 0 };
    err = probe_reader(&r, path, out);
    if (file_fstat(r.handle, &fi) == 0)
        out->modified = fi.modified;
    mr_close(&r);
    return err;
}
