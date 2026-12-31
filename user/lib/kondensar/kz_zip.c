/*
 * kz_zip.c - zip archives, read and written (APPNOTE.TXT, PKWARE's spec).
 *
 * A zip file is a row of entries - each a LOCAL HEADER (name, method,
 * sizes, CRC-32), its data, and when bit 3 of its flags is set a DATA
 * DESCRIPTOR after the data with the sizes it didn't know yet - followed
 * by the CENTRAL DIRECTORY (one record per entry, with where its local
 * header is) and the END OF CENTRAL DIRECTORY record (EOCD), which says
 * where the directory starts. Readers start at the end: we find the EOCD
 * within the file's last 64 KiB + 22 bytes, read the directory, and trust
 * the local header only for where the data begins (the directory is what
 * every zip tool trusts, and a data descriptor makes the local sizes 0).
 *
 * ZIP64: a size or offset that doesn't fit 32 bits is 0xFFFFFFFF in the
 * record and the real value is in a "zip64 extra field" (id 0x0001); more
 * than 65535 entries or a directory past 4 GiB needs the ZIP64 EOCD
 * record, found through a locator just before the EOCD.
 *
 * NAMES are CP437 unless bit 11 says UTF-8; an Info-ZIP "Unicode Path"
 * extra field (0x7075) gives a UTF-8 name too, when its CRC-32 matches the
 * plain name's bytes.
 *
 * Every number read is checked against the file's size before use: a
 * damaged or hostile zip gives KZ_ERR_CORRUPT, never a read out of range.
 *
 * WRITING: entries are written one by one with their final local header
 * patched in after the data (we always write to a file we can seek in),
 * so no data descriptors are needed; ZIP64 fields only where a size,
 * an offset or the entry count needs them. Names are UTF-8 with bit 11
 * set when not plain ASCII; files 0644, folders 0755 (Unix "made by").
 */
#include "kz_internal.h"

#define SIG_LOCAL       0x04034b50u
#define SIG_CENTRAL     0x02014b50u
#define SIG_EOCD        0x06054b50u
#define SIG_EOCD64      0x06064b50u
#define SIG_LOCATOR64   0x07064b50u

#define FLAG_ENCRYPTED  0x0001u
#define FLAG_DESCRIPTOR 0x0008u
#define FLAG_STRONG     0x0040u
#define FLAG_UTF8       0x0800u

#define LOCAL_SIZE      30
#define CENTRAL_SIZE    46
#define EOCD_SIZE       22
#define EOCD64_SIZE     56
#define LOCATOR64_SIZE  20

/* ---------------------------------------------------------------- times -- */

/* Days since 1970-01-01 of a date (proleptic Gregorian). */
static int64_t days_from_civil(int64_t y, unsigned m, unsigned d)
{
    y -= m <= 2;
    int64_t era = (y >= 0 ? y : y - 399) / 400;
    unsigned yoe = (unsigned)(y - era * 400);
    unsigned doy = (153 * (m + (m > 2 ? (unsigned)-3 : 9)) + 2) / 5 + d - 1;
    unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return era * 146097 + (int64_t)doe - 719468;
}

static int64_t dos_to_unix(uint16_t time, uint16_t date)
{
    unsigned year = 1980 + (date >> 9), month = (date >> 5) & 15, day = date & 31;
    unsigned hour = time >> 11, minute = (time >> 5) & 63, second = (time & 31) * 2;
    if (month < 1 || month > 12 || day < 1 || hour > 23 || minute > 59 || second > 59)
        return 0;
    return days_from_civil(year, month, day) * 86400 + hour * 3600 + minute * 60 + second;
}

static void unix_to_dos(int64_t t, uint16_t *time, uint16_t *date)
{
    if (t < 315532800)                      /* before 1980: the earliest DOS date */
        t = 315532800;
    int64_t days = t / 86400, secs = t % 86400;
    /* civil_from_days */
    int64_t z = days + 719468;
    int64_t era = (z >= 0 ? z : z - 146096) / 146097;
    unsigned doe = (unsigned)(z - era * 146097);
    unsigned yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    int64_t y = (int64_t)yoe + era * 400;
    unsigned doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    unsigned mp = (5 * doy + 2) / 153;
    unsigned d = doy - (153 * mp + 2) / 5 + 1;
    unsigned m = mp < 10 ? mp + 3 : mp - 9;
    y += m <= 2;
    if (y > 2107)
        y = 2107;
    *date = (uint16_t)(((y - 1980) << 9) | (m << 5) | d);
    *time = (uint16_t)(((secs / 3600) << 11) | (((secs / 60) % 60) << 5) | ((secs % 60) / 2));
}

/* ---------------------------------------------------------------- reading -- */

int kz_zip_probe(struct kz_source *s, struct kz_result *r)
{
    uint8_t head[4];
    if (s->size >= 4 && kz_source_read(s, 0, head, 4, r) == KZ_OK) {
        uint32_t sig = kz_le32(head);
        if (sig == SIG_LOCAL || sig == SIG_EOCD || sig == 0x08074b50u)
            return KZ_OK;
    }
    /* A zip with something in front (a self-extracting one): look for the
     * end record. */
    if (s->size < EOCD_SIZE)
        return KZ_ERR_FORMAT;
    uint64_t tail = s->size < 65535 + EOCD_SIZE ? s->size : 65535 + EOCD_SIZE;
    uint8_t *buffer = malloc((size_t)tail);
    if (buffer == NULL)
        return KZ_ERR_NO_MEMORY;
    int st = kz_source_read(s, s->size - tail, buffer, (size_t)tail, r);
    int found = KZ_ERR_FORMAT;
    for (size_t i = (size_t)tail - EOCD_SIZE + 1; st == KZ_OK && i-- > 0;) {
        if (kz_le32(buffer + i) == SIG_EOCD &&
            i + EOCD_SIZE + kz_le16(buffer + i + 20) == tail) {
            found = KZ_OK;
            break;
        }
    }
    free(buffer);
    return found;
}

/* Where the end record is, and what it says. */
struct zip_end {
    uint64_t entries, cd_size, cd_offset;
    uint64_t end_pos;               /* where the directory should end       */
};

static int find_end(struct kz_archive *a, struct zip_end *e, struct kz_result *r)
{
    struct kz_source *s = &a->source;
    if (s->size < EOCD_SIZE)
        return kz_fail(r, KZ_ERR_CORRUPT, 0, "%s: damaged zip (too short)", a->name);
    uint64_t tail = s->size < 65535 + EOCD_SIZE ? s->size : 65535 + EOCD_SIZE;
    uint8_t *buffer = malloc((size_t)tail);
    if (buffer == NULL)
        return kz_fail(r, KZ_ERR_NO_MEMORY, 0, "out of memory");
    int st = kz_source_read(s, s->size - tail, buffer, (size_t)tail, r);
    if (st != KZ_OK) {
        free(buffer);
        return st;
    }
    /* The last end record whose comment reaches the end of the file;
     * failing that, the last one at all. */
    size_t at = (size_t)-1, loose = (size_t)-1;
    for (size_t i = (size_t)tail - EOCD_SIZE + 1; i-- > 0;) {
        if (kz_le32(buffer + i) != SIG_EOCD)
            continue;
        if (loose == (size_t)-1)
            loose = i;
        if (i + EOCD_SIZE + kz_le16(buffer + i + 20) == tail) {
            at = i;
            break;
        }
    }
    if (at == (size_t)-1)
        at = loose;
    if (at == (size_t)-1) {
        free(buffer);
        return kz_fail(r, KZ_ERR_CORRUPT, 0,
                       "%s: damaged zip (no end of central directory: cut short?)", a->name);
    }
    const uint8_t *eocd = buffer + at;
    uint64_t eocd_pos = s->size - tail + at;
    uint16_t disk = kz_le16(eocd + 4), cd_disk = kz_le16(eocd + 6);
    uint16_t here = kz_le16(eocd + 8), total = kz_le16(eocd + 10);
    e->entries = total;
    e->cd_size = kz_le32(eocd + 12);
    e->cd_offset = kz_le32(eocd + 16);
    e->end_pos = eocd_pos;
    free(buffer);

    bool want64 = total == 0xFFFF || here == 0xFFFF || e->cd_size == 0xFFFFFFFFu ||
                  e->cd_offset == 0xFFFFFFFFu;
    uint8_t loc[LOCATOR64_SIZE];
    bool have_locator = false;
    if (eocd_pos >= LOCATOR64_SIZE) {
        st = kz_source_read(s, eocd_pos - LOCATOR64_SIZE, loc, sizeof loc, r);
        if (st != KZ_OK)
            return st;
        have_locator = kz_le32(loc) == SIG_LOCATOR64;
    }
    if (have_locator) {
        uint64_t rec = kz_le64(loc + 8);
        uint8_t z[EOCD64_SIZE];
        if (kz_le32(loc + 4) != 0 || kz_le32(loc + 16) > 1)
            return kz_fail(r, KZ_ERR_UNSUPPORTED, 0,
                           "%s: a zip split over several files is not supported", a->name);
        if (rec > eocd_pos - LOCATOR64_SIZE || eocd_pos - LOCATOR64_SIZE - rec < EOCD64_SIZE)
            return kz_fail(r, KZ_ERR_CORRUPT, 0, "%s: damaged zip (bad ZIP64 locator)", a->name);
        st = kz_source_read(s, rec, z, sizeof z, r);
        if (st != KZ_OK)
            return st;
        if (kz_le32(z) != SIG_EOCD64)
            return kz_fail(r, KZ_ERR_CORRUPT, 0, "%s: damaged zip (no ZIP64 end record)", a->name);
        if (kz_le32(z + 16) != 0 || kz_le32(z + 20) != 0)
            return kz_fail(r, KZ_ERR_UNSUPPORTED, 0,
                           "%s: a zip split over several files is not supported", a->name);
        e->entries = kz_le64(z + 32);
        e->cd_size = kz_le64(z + 40);
        e->cd_offset = kz_le64(z + 48);
        e->end_pos = rec;
    } else if (want64 && total == 0xFFFF && e->cd_offset == 0xFFFFFFFFu) {
        return kz_fail(r, KZ_ERR_CORRUPT, 0, "%s: damaged zip (ZIP64 record missing)", a->name);
    } else if (disk != 0 || cd_disk != 0 || here != total) {
        return kz_fail(r, KZ_ERR_UNSUPPORTED, 0,
                       "%s: a zip split over several files is not supported", a->name);
    }
    return KZ_OK;
}

/* The values of a zip64 extra field that the record marked 0xFFFFFFFF. */
static void zip64_extra(const uint8_t *extra, size_t length, uint64_t *usize, uint64_t *csize,
                        uint64_t *offset, bool *zip64)
{
    size_t i = 0;
    while (i + 4 <= length) {
        uint16_t id = kz_le16(extra + i), n = kz_le16(extra + i + 2);
        if (i + 4 + n > length)
            break;
        if (id == 0x0001) {
            const uint8_t *p = extra + i + 4;
            size_t left = n;
            *zip64 = true;
            if (*usize == 0xFFFFFFFFu && left >= 8) { *usize = kz_le64(p); p += 8; left -= 8; }
            if (*csize == 0xFFFFFFFFu && left >= 8) { *csize = kz_le64(p); p += 8; left -= 8; }
            if (offset != NULL && *offset == 0xFFFFFFFFu && left >= 8)
                *offset = kz_le64(p);
            return;
        }
        i += 4 + (size_t)n;
    }
}

/* The Info-ZIP Unicode Path field (0x7075): version 1, CRC-32 of the
 * plain name, the UTF-8 name. NULL if absent or stale. */
static char *unicode_path(const uint8_t *extra, size_t length, const uint8_t *raw, size_t raw_len)
{
    size_t i = 0;
    while (i + 4 <= length) {
        uint16_t id = kz_le16(extra + i), n = kz_le16(extra + i + 2);
        if (i + 4 + n > length)
            break;
        if (id == 0x7075 && n >= 5 && extra[i + 4] == 1 &&
            kz_le32(extra + i + 5) == crc32(0, raw, raw_len))
            return kz_name_from_utf8(extra + i + 9, n - 5u);
        i += 4 + (size_t)n;
    }
    return NULL;
}

static const char *method_name(unsigned method)
{
    switch (method) {
    case 1: return "Shrink";
    case 6: return "Implode";
    case 9: return "Deflate64";
    case 12: return "bzip2";
    case 14: return "LZMA";
    case 93: return "Zstandard";
    case 95: return "xz";
    case 98: return "PPMd";
    case 99: return "AES encryption";
    default: return "an unknown method";
    }
}

int kz_zip_read_index(struct kz_archive *a, struct kz_result *r)
{
    struct zip_end e = { 0, 0, 0, 0 };
    int st = find_end(a, &e, r);
    if (st != KZ_OK)
        return st;
    struct kz_source *s = &a->source;
    /* A zip with something in front: the offsets count from the zip's
     * own start, which is where the directory really ends minus its size. */
    uint64_t shift = 0;
    if (e.cd_offset <= e.end_pos && e.cd_size <= e.end_pos - e.cd_offset &&
        e.cd_offset + e.cd_size < e.end_pos) {
        uint8_t sig[4];
        if (kz_source_read(s, e.cd_offset, sig, 4, NULL) != KZ_OK || kz_le32(sig) != SIG_CENTRAL)
            shift = e.end_pos - (e.cd_offset + e.cd_size);
    }
    if (e.cd_offset > s->size || e.cd_size > s->size - e.cd_offset ||
        shift > s->size - e.cd_offset - e.cd_size)
        return kz_fail(r, KZ_ERR_CORRUPT, 0,
                       "%s: damaged zip (the central directory lies past the end: cut short?)",
                       a->name);
    if (e.entries > e.cd_size / CENTRAL_SIZE)
        return kz_fail(r, KZ_ERR_CORRUPT, 0,
                       "%s: damaged zip (%lu entries can't fit in its directory)", a->name,
                       (unsigned long)e.entries);
    const struct kz_limits *lim = &a->options.limits;
    if (lim->max_entries != 0 && e.entries > lim->max_entries)
        return kz_fail(r, KZ_ERR_LIMIT, 0,
                       "%s: %lu entries, more than the limit of %lu (a zip bomb?)", a->name,
                       (unsigned long)e.entries, (unsigned long)lim->max_entries);

    struct kz_reader rd;
    st = kz_reader_init(&rd, s, e.cd_offset + shift, e.cd_size, r);
    if (st != KZ_OK)
        return st;
    uint8_t *var = malloc(3 * 65536);       /* name, extra (comment skipped) */
    if (var == NULL) {
        kz_reader_free(&rd);
        return kz_fail(r, KZ_ERR_NO_MEMORY, 0, "out of memory");
    }
    for (uint64_t i = 0; i < e.entries && st == KZ_OK; i++) {
        uint8_t h[CENTRAL_SIZE];
        st = kz_reader_read_exact(&rd, h, sizeof h, r);
        if (st != KZ_OK)
            break;
        if (kz_le32(h) != SIG_CENTRAL) {
            st = kz_fail(r, KZ_ERR_CORRUPT, 0, "%s: damaged zip (entry %lu of the directory)",
                         a->name, (unsigned long)i + 1);
            break;
        }
        uint16_t made_by = kz_le16(h + 4), flags = kz_le16(h + 8), method = kz_le16(h + 10);
        uint16_t mtime = kz_le16(h + 12), mdate = kz_le16(h + 14);
        uint32_t crc = kz_le32(h + 16);
        uint64_t csize = kz_le32(h + 20), usize = kz_le32(h + 24);
        uint16_t name_len = kz_le16(h + 28), extra_len = kz_le16(h + 30);
        uint16_t comment_len = kz_le16(h + 32);
        uint32_t external = kz_le32(h + 38);
        uint64_t offset = kz_le32(h + 42);
        st = kz_reader_read_exact(&rd, var, name_len, r);
        if (st == KZ_OK)
            st = kz_reader_read_exact(&rd, var + 65536, extra_len, r);
        if (st == KZ_OK)
            st = kz_reader_read_exact(&rd, var + 131072, comment_len, r);
        if (st != KZ_OK)
            break;
        bool zip64 = false;
        zip64_extra(var + 65536, extra_len, &usize, &csize, &offset, &zip64);

        struct kz_entry_x *x;
        st = kz_archive_add_entry(a, &x, r);
        if (st != KZ_OK)
            break;
        char *name = NULL;
        bool utf8 = (flags & FLAG_UTF8) != 0;
        if (!utf8) {
            name = unicode_path(var + 65536, extra_len, var, name_len);
            utf8 = name != NULL;
        }
        if (name == NULL)
            name = utf8 ? kz_name_from_utf8(var, name_len) : kz_name_from_cp437(var, name_len);
        if (name == NULL) {
            st = kz_fail(r, KZ_ERR_NO_MEMORY, 0, "out of memory");
            break;
        }
        bool nul = memchr(var, 0, name_len) != NULL;
        /* A folder: a name ending in '/' (or '\' from old Windows tools). */
        size_t n = strlen(name);
        bool folder = n > 0 && (name[n - 1] == '/' || name[n - 1] == '\\');
        while (n > 1 && (name[n - 1] == '/' || name[n - 1] == '\\'))
            name[--n] = '\0';
        unsigned host = made_by >> 8;
        uint32_t mode = host == 3 ? external >> 16 : 0;
        enum kz_entry_type type = KZ_ENTRY_FILE;
        if (folder || (external & 0x10) || (mode & 0170000) == 0040000)
            type = KZ_ENTRY_FOLDER;
        else if ((mode & 0170000) == 0120000)
            type = KZ_ENTRY_SYMLINK;
        else if ((mode & 0170000) != 0 && (mode & 0170000) != 0100000)
            type = KZ_ENTRY_OTHER;

        x->pub.name = name;             /* freed by kz_close, even on failure */
        st = kz_archive_count_names(a, name, NULL, r);
        if (st != KZ_OK)
            break;
        x->pub.type = type;
        x->pub.size = type == KZ_ENTRY_FOLDER ? 0 : usize;
        x->pub.compressed = csize;
        x->pub.modified = dos_to_unix(mtime, mdate);
        x->pub.mode = mode & 07777;
        x->pub.crc32 = crc;
        x->pub.method = method;
        x->zip_flags = flags;
        x->data_offset = offset + shift;
        if (utf8)
            x->pub.flags |= KZ_ENTRY_UTF8;
        if (zip64)
            x->pub.flags |= KZ_ENTRY_ZIP64;
        if ((flags & (FLAG_ENCRYPTED | FLAG_STRONG)) || method == 99)
            x->pub.flags |= KZ_ENTRY_ENCRYPTED;
        else if (method != 0 && method != 8 && type != KZ_ENTRY_FOLDER)
            x->pub.flags |= KZ_ENTRY_UNSUPPORTED;
        bool top = false;
        if (nul) {
            x->pub.flags |= KZ_ENTRY_UNSAFE;
            kz_strlcpy(x->unsafe_why, "a NUL character in the name", sizeof x->unsafe_why);
        } else if (kz_name_check(name, &top, x->unsafe_why, sizeof x->unsafe_why) != KZ_OK &&
                   !(top && type == KZ_ENTRY_FOLDER)) {
            x->pub.flags |= KZ_ENTRY_UNSAFE;
        }
        if (x->data_offset > s->size) {
            x->pub.flags |= KZ_ENTRY_UNSAFE;
            kz_strlcpy(x->unsafe_why, "damaged: its data lies past the end", sizeof x->unsafe_why);
        }
    }
    free(var);
    kz_reader_free(&rd);
    return st;
}

/* --------------------------------------------------------- entry data -- */

struct kz_zip_io {
    struct kz_reader reader;
    struct kz_raw_stream raw;
    struct kz_inflate *inflate;
    struct kz_checked checked;
};

struct kz_zip_io *kz_zip_open_entry(struct kz_archive *a, size_t index, struct kz_result *r)
{
    struct kz_entry_x *x = &a->entries[index];
    const char *name = x->pub.name;
    if (x->pub.flags & KZ_ENTRY_ENCRYPTED) {
        kz_fail(r, KZ_ERR_ENCRYPTED, 0,
                "%s: encrypted - Kondensar can't open encrypted zip entries", name);
        return NULL;
    }
    if (x->pub.flags & KZ_ENTRY_UNSUPPORTED) {
        kz_fail(r, KZ_ERR_UNSUPPORTED, 0, "%s: compressed with %s (method %u), not supported",
                name, method_name(x->pub.method), (unsigned)x->pub.method);
        return NULL;
    }
    uint8_t h[LOCAL_SIZE];
    int st = kz_source_read(&a->source, x->data_offset, h, sizeof h, r);
    if (st != KZ_OK)
        return NULL;
    if (kz_le32(h) != SIG_LOCAL) {
        kz_fail(r, KZ_ERR_CORRUPT, 0, "%s: damaged zip (no local header where the directory says)",
                name);
        return NULL;
    }
    uint64_t start = x->data_offset + LOCAL_SIZE + kz_le16(h + 26) + kz_le16(h + 28);
    struct kz_zip_io *io = malloc(sizeof *io);
    if (io == NULL) {
        kz_fail(r, KZ_ERR_NO_MEMORY, 0, "out of memory");
        return NULL;
    }
    memset(io, 0, sizeof *io);
    st = kz_reader_init(&io->reader, &a->source, start, x->pub.compressed, r);
    if (st != KZ_OK) {
        free(io);
        return NULL;
    }
    struct kz_stream *inner;
    if (x->pub.method == 8) {
        io->inflate = kz_inflate_new(&io->reader);
        if (io->inflate == NULL) {
            kz_reader_free(&io->reader);
            free(io);
            kz_fail(r, KZ_ERR_NO_MEMORY, 0, "out of memory");
            return NULL;
        }
        inner = kz_inflate_stream(io->inflate);
    } else {
        kz_raw_stream_init(&io->raw, &io->reader);
        inner = &io->raw.base;
    }
    kz_checked_init(&io->checked, inner, x->pub.size, true, x->pub.crc32, name);
    return io;
}

struct kz_stream *kz_zip_io_stream(struct kz_zip_io *io)
{
    return &io->checked.base;
}

void kz_zip_close_entry(struct kz_zip_io *io)
{
    if (io == NULL)
        return;
    kz_inflate_free(io->inflate);
    kz_reader_free(&io->reader);
    free(io);
}

/* ---------------------------------------------------------------- writing -- */

struct zip_record {                 /* one central directory record          */
    char    *name;                  /* as stored ('/' after a folder)        */
    uint16_t method, flags, dos_time, dos_date;
    uint32_t crc;
    uint64_t csize, usize, offset;
    uint32_t external;
    bool     zip64;                 /* the local header has a zip64 field    */
};

struct kz_zip_writer {
    struct kz_file_sink *out;
    int level;
    struct zip_record *records;
    size_t count, capacity;
};

struct kz_zip_writer *kz_zip_writer_new(struct kz_file_sink *out, int level)
{
    struct kz_zip_writer *w = malloc(sizeof *w);
    if (w != NULL) {
        memset(w, 0, sizeof *w);
        w->out = out;
        w->level = level;
    }
    return w;
}

void kz_zip_writer_free(struct kz_zip_writer *w)
{
    if (w == NULL)
        return;
    for (size_t i = 0; i < w->count; i++) {
        free(w->records[i].name);
    }
    free(w->records);
    free(w);
}

static struct zip_record *new_record(struct kz_zip_writer *w, struct kz_result *r)
{
    if (w->count == w->capacity) {
        size_t capacity = w->capacity ? w->capacity * 2 : 64;
        struct zip_record *more = realloc(w->records, capacity * sizeof *more);
        if (more == NULL) {
            kz_fail(r, KZ_ERR_NO_MEMORY, 0, "out of memory");
            return NULL;
        }
        w->records = more;
        w->capacity = capacity;
    }
    struct zip_record *rec = &w->records[w->count++];
    memset(rec, 0, sizeof *rec);
    return rec;
}

static bool ascii(const char *s)
{
    for (; *s; s++)
        if ((unsigned char)*s >= 0x80)
            return false;
    return true;
}

/* A local header; zip64: sizes 0xFFFFFFFF and a 20-byte zip64 field. */
static int write_local(struct kz_zip_writer *w, const struct zip_record *rec, struct kz_result *r)
{
    size_t name_len = strlen(rec->name);
    uint8_t h[LOCAL_SIZE + 20];
    kz_put32(h, SIG_LOCAL);
    kz_put16(h + 4, rec->zip64 ? 45 : 20);
    kz_put16(h + 6, rec->flags);
    kz_put16(h + 8, rec->method);
    kz_put16(h + 10, rec->dos_time);
    kz_put16(h + 12, rec->dos_date);
    kz_put32(h + 14, rec->crc);
    kz_put32(h + 18, rec->zip64 ? 0xFFFFFFFFu : (uint32_t)rec->csize);
    kz_put32(h + 22, rec->zip64 ? 0xFFFFFFFFu : (uint32_t)rec->usize);
    kz_put16(h + 26, (uint16_t)name_len);
    kz_put16(h + 28, rec->zip64 ? 20 : 0);
    int st = kz_sink_write(&w->out->base, h, LOCAL_SIZE, r);
    if (st == KZ_OK)
        st = kz_sink_write(&w->out->base, rec->name, name_len, r);
    if (st == KZ_OK && rec->zip64) {
        uint8_t z[20];
        kz_put16(z, 0x0001);
        kz_put16(z + 2, 16);
        kz_put64(z + 4, rec->usize);
        kz_put64(z + 12, rec->csize);
        st = kz_sink_write(&w->out->base, z, sizeof z, r);
    }
    return st;
}

int kz_zip_writer_add(struct kz_zip_writer *w, const char *name, bool folder, uint64_t size,
                      int64_t mtime, struct kz_stream *in,
                      bool (*tick)(uint64_t bytes, void *context), void *context,
                      uint32_t *crc_out, struct kz_result *r)
{
    size_t n = strlen(name);
    if (n + 1 > 0xFFFF)
        return kz_fail(r, KZ_ERR_NAME_TOO_LONG, 0, "%s: the name is too long for zip", name);
    struct zip_record *rec = new_record(w, r);
    if (rec == NULL)
        return KZ_ERR_NO_MEMORY;
    rec->name = malloc(n + 2);
    if (rec->name == NULL) {
        w->count--;
        return kz_fail(r, KZ_ERR_NO_MEMORY, 0, "out of memory");
    }
    memcpy(rec->name, name, n + 1);
    if (folder && (n == 0 || name[n - 1] != '/'))
        memcpy(rec->name + n, "/", 2);
    rec->flags = ascii(name) ? 0 : FLAG_UTF8;
    unix_to_dos(mtime, &rec->dos_time, &rec->dos_date);
    rec->external = folder ? (0040755u << 16) | 0x10 : (0100644u << 16);
    rec->offset = w->out->offset;
    bool deflate = !folder && size > 0 && w->level > 0;
    rec->method = deflate ? 8 : 0;
    /* Deflate never grows a block by more than a few bytes (tdefl falls
     * back to stored blocks), so 16 MiB of room is plenty. */
    rec->zip64 = !folder && size > 0xFF000000ull;
    int st = write_local(w, rec, r);
    if (st != KZ_OK)
        return st;
    uint64_t data_start = w->out->offset;
    if (!folder) {
        struct kz_deflate *d = NULL;
        struct kz_sink *sink = &w->out->base;
        if (deflate) {
            d = kz_deflate_new(&w->out->base, w->level);
            if (d == NULL)
                return kz_fail(r, KZ_ERR_NO_MEMORY, 0, "out of memory");
            sink = kz_deflate_sink(d);
        }
        uint8_t *buffer = malloc(KZ_BUFFER);
        if (buffer == NULL) {
            kz_deflate_free(d);
            return kz_fail(r, KZ_ERR_NO_MEMORY, 0, "out of memory");
        }
        uint32_t crc = 0;
        uint64_t total = 0;
        for (;;) {
            size_t got = 0;
            st = kz_stream_read(in, buffer, KZ_BUFFER, &got, r);
            if (st != KZ_OK || got == 0)
                break;
            crc = crc32(crc, buffer, got);
            total += got;
            st = kz_sink_write(sink, buffer, got, r);
            if (st != KZ_OK)
                break;
            if (tick != NULL && !tick(got, context)) {
                st = kz_fail(r, KZ_ERR_CANCELLED, 0, "cancelled");
                break;
            }
        }
        if (st == KZ_OK && d != NULL)
            st = kz_deflate_finish(d, r);
        kz_deflate_free(d);
        free(buffer);
        if (st != KZ_OK)
            return st;
        rec->crc = crc;
        rec->usize = total;
        rec->csize = w->out->offset - data_start;
        if (!rec->zip64 && (rec->usize > 0xFFFFFFFEull || rec->csize > 0xFFFFFFFEull))
            return kz_fail(r, KZ_ERR_IO, 0, "%s: it grew past 4 GiB while being read", name);
        if (crc_out != NULL)
            *crc_out = crc;
    }
    /* The local header again, now with the CRC and the sizes. */
    uint8_t fix[12];
    kz_put32(fix, rec->crc);
    kz_put32(fix + 4, rec->zip64 ? 0xFFFFFFFFu : (uint32_t)rec->csize);
    kz_put32(fix + 8, rec->zip64 ? 0xFFFFFFFFu : (uint32_t)rec->usize);
    st = kz_file_sink_patch(w->out, rec->offset + 14, fix, sizeof fix, r);
    if (st == KZ_OK && rec->zip64) {
        uint8_t z[16];
        kz_put64(z, rec->usize);
        kz_put64(z + 8, rec->csize);
        st = kz_file_sink_patch(w->out, rec->offset + LOCAL_SIZE + strlen(rec->name) + 4, z,
                                sizeof z, r);
    }
    return st;
}

/* kz_add: an entry of an existing zip, copied as it is (header and data,
 * without its data descriptor, whose values go into the new headers). */
int kz_zip_writer_copy(struct kz_zip_writer *w, struct kz_archive *from, size_t index,
                       struct kz_result *r)
{
    struct kz_entry_x *x = &from->entries[index];
    uint8_t h[LOCAL_SIZE];
    int st = kz_source_read(&from->source, x->data_offset, h, sizeof h, r);
    if (st != KZ_OK)
        return st;
    if (kz_le32(h) != SIG_LOCAL)
        return kz_fail(r, KZ_ERR_CORRUPT, 0, "%s: damaged zip (no local header)", x->pub.name);
    uint64_t data = x->data_offset + LOCAL_SIZE + kz_le16(h + 26) + kz_le16(h + 28);
    struct zip_record *rec = new_record(w, r);
    if (rec == NULL)
        return KZ_ERR_NO_MEMORY;
    /* Keep the name exactly as the old archive had it, UTF-8 now. */
    size_t n = strlen(x->pub.name);
    rec->name = malloc(n + 2);
    if (rec->name == NULL) {
        w->count--;
        return kz_fail(r, KZ_ERR_NO_MEMORY, 0, "out of memory");
    }
    memcpy(rec->name, x->pub.name, n + 1);
    if (x->pub.type == KZ_ENTRY_FOLDER)
        memcpy(rec->name + n, "/", 2);
    rec->flags = (uint16_t)((x->zip_flags & ~(FLAG_DESCRIPTOR | FLAG_UTF8)) |
                            (ascii(rec->name) ? 0 : FLAG_UTF8));
    rec->method = x->pub.method;
    unix_to_dos(x->pub.modified, &rec->dos_time, &rec->dos_date);
    rec->crc = x->pub.crc32;
    rec->csize = x->pub.compressed;
    rec->usize = x->pub.size;
    rec->zip64 = rec->csize > 0xFF000000ull || rec->usize > 0xFF000000ull;
    uint32_t mode = x->pub.mode != 0 ? x->pub.mode
                                     : (x->pub.type == KZ_ENTRY_FOLDER ? 0755u : 0644u);
    uint32_t kind = x->pub.type == KZ_ENTRY_FOLDER ? 0040000u
                    : x->pub.type == KZ_ENTRY_SYMLINK ? 0120000u : 0100000u;
    rec->external = ((kind | (mode & 07777)) << 16) | (x->pub.type == KZ_ENTRY_FOLDER ? 0x10 : 0);
    rec->offset = w->out->offset;
    st = write_local(w, rec, r);
    if (st != KZ_OK)
        return st;
    struct kz_reader rd;
    st = kz_reader_init(&rd, &from->source, data, x->pub.compressed, r);
    if (st != KZ_OK)
        return st;
    for (;;) {
        const uint8_t *p;
        size_t got;
        st = kz_reader_peek(&rd, &p, &got, r);
        if (st != KZ_OK || got == 0)
            break;
        st = kz_sink_write(&w->out->base, p, got, r);
        if (st != KZ_OK)
            break;
        kz_reader_consume(&rd, got);
    }
    kz_reader_free(&rd);
    return st;
}

int kz_zip_writer_finish(struct kz_zip_writer *w, struct kz_result *r)
{
    struct kz_sink *out = &w->out->base;
    uint64_t cd_start = w->out->offset;
    int st = KZ_OK;
    for (size_t i = 0; i < w->count && st == KZ_OK; i++) {
        struct zip_record *rec = &w->records[i];
        bool big_u = rec->zip64 || rec->usize >= 0xFFFFFFFFull;
        bool big_c = rec->zip64 || rec->csize >= 0xFFFFFFFFull;
        bool big_o = rec->offset >= 0xFFFFFFFFull;
        uint8_t z[28];
        size_t zn = 0;
        if (big_u || big_c || big_o) {
            kz_put16(z, 0x0001);
            zn = 4;
            if (big_u) { kz_put64(z + zn, rec->usize); zn += 8; }
            if (big_c) { kz_put64(z + zn, rec->csize); zn += 8; }
            if (big_o) { kz_put64(z + zn, rec->offset); zn += 8; }
            kz_put16(z + 2, (uint16_t)(zn - 4));
        }
        size_t name_len = strlen(rec->name);
        uint8_t h[CENTRAL_SIZE];
        kz_put32(h, SIG_CENTRAL);
        kz_put16(h + 4, (uint16_t)(3u << 8 | (zn ? 45 : 20)));  /* made by: Unix */
        kz_put16(h + 6, zn ? 45 : 20);
        kz_put16(h + 8, rec->flags);
        kz_put16(h + 10, rec->method);
        kz_put16(h + 12, rec->dos_time);
        kz_put16(h + 14, rec->dos_date);
        kz_put32(h + 16, rec->crc);
        kz_put32(h + 20, big_c ? 0xFFFFFFFFu : (uint32_t)rec->csize);
        kz_put32(h + 24, big_u ? 0xFFFFFFFFu : (uint32_t)rec->usize);
        kz_put16(h + 28, (uint16_t)name_len);
        kz_put16(h + 30, (uint16_t)zn);
        kz_put16(h + 32, 0);
        kz_put16(h + 34, 0);
        kz_put16(h + 36, 0);
        kz_put32(h + 38, rec->external);
        kz_put32(h + 42, big_o ? 0xFFFFFFFFu : (uint32_t)rec->offset);
        st = kz_sink_write(out, h, sizeof h, r);
        if (st == KZ_OK)
            st = kz_sink_write(out, rec->name, name_len, r);
        if (st == KZ_OK && zn > 0)
            st = kz_sink_write(out, z, zn, r);
    }
    if (st != KZ_OK)
        return st;
    uint64_t cd_end = w->out->offset;
    uint64_t cd_size = cd_end - cd_start;
    bool need64 = w->count >= 0xFFFF || cd_size >= 0xFFFFFFFFull || cd_start >= 0xFFFFFFFFull;
    if (need64) {
        uint8_t z[EOCD64_SIZE + LOCATOR64_SIZE];
        kz_put32(z, SIG_EOCD64);
        kz_put64(z + 4, EOCD64_SIZE - 12);
        kz_put16(z + 12, 3u << 8 | 45);
        kz_put16(z + 14, 45);
        kz_put32(z + 16, 0);
        kz_put32(z + 20, 0);
        kz_put64(z + 24, w->count);
        kz_put64(z + 32, w->count);
        kz_put64(z + 40, cd_size);
        kz_put64(z + 48, cd_start);
        uint8_t *l = z + EOCD64_SIZE;
        kz_put32(l, SIG_LOCATOR64);
        kz_put32(l + 4, 0);
        kz_put64(l + 8, cd_end);
        kz_put32(l + 16, 1);
        st = kz_sink_write(out, z, sizeof z, r);
        if (st != KZ_OK)
            return st;
    }
    uint8_t e[EOCD_SIZE];
    uint16_t count16 = w->count >= 0xFFFF ? 0xFFFF : (uint16_t)w->count;
    kz_put32(e, SIG_EOCD);
    kz_put16(e + 4, 0);
    kz_put16(e + 6, 0);
    kz_put16(e + 8, count16);
    kz_put16(e + 10, count16);
    kz_put32(e + 12, cd_size >= 0xFFFFFFFFull ? 0xFFFFFFFFu : (uint32_t)cd_size);
    kz_put32(e + 16, cd_start >= 0xFFFFFFFFull ? 0xFFFFFFFFu : (uint32_t)cd_start);
    kz_put16(e + 20, 0);
    st = kz_sink_write(out, e, sizeof e, r);
    if (st == KZ_OK)
        st = kz_file_sink_flush(w->out, r);
    return st;
}
