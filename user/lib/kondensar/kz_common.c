/*
 * kz_common.c - Kondensar's small pieces: results and status names, limits,
 * strings, the source an archive is read from and the buffered reader
 * over it, progress and reports.
 */
#include "kz_internal.h"
#include <stdarg.h>

/* ------------------------------------------------------------ results -- */

void kz_result_clear(struct kz_result *r)
{
    if (r != NULL)
        memset(r, 0, sizeof *r);
}

int kz_fail(struct kz_result *r, int status, int os_error, const char *format, ...)
{
    if (r == NULL)
        return status;
    /* The first error is the one that counts: a later "cleanup failed"
     * must not hide why it all stopped. */
    if (r->status != KZ_OK && r->status != KZ_SKIPPED)
        return r->status;
    r->status = status;
    r->os_error = os_error;
    va_list args;
    va_start(args, format);
    vsnprintf(r->message, sizeof r->message, format, args);
    va_end(args);
    return status;
}

const char *kz_status_name(int status)
{
    switch (status) {
    case KZ_OK:                 return "done";
    case KZ_SKIPPED:            return "done, some entries skipped";
    case KZ_ERR_IO:             return "read or write error";
    case KZ_ERR_NO_MEMORY:      return "out of memory";
    case KZ_ERR_NOT_FOUND:      return "not found";
    case KZ_ERR_ARGUMENT:       return "wrong request";
    case KZ_ERR_FORMAT:         return "not an archive";
    case KZ_ERR_CORRUPT:        return "damaged archive";
    case KZ_ERR_CRC:            return "checksum error";
    case KZ_ERR_UNSUPPORTED:    return "not supported";
    case KZ_ERR_ENCRYPTED:      return "encrypted";
    case KZ_ERR_UNSAFE_PATH:    return "unsafe name";
    case KZ_ERR_LINK:           return "link";
    case KZ_ERR_BAD_NAME:       return "name not allowed here";
    case KZ_ERR_NAME_TOO_LONG:  return "name too long";
    case KZ_ERR_EXISTS:         return "already exists";
    case KZ_ERR_LIMIT:          return "over a safety limit";
    case KZ_ERR_NO_SPACE:       return "not enough space";
    case KZ_ERR_TOO_BIG_FOR_FS: return "too big for this disk";
    case KZ_ERR_CANCELLED:      return "cancelled";
    default:                    return "unknown error";
    }
}

const char *kz_format_name(enum kz_format format)
{
    switch (format) {
    case KZ_FORMAT_ZIP:    return "zip";
    case KZ_FORMAT_TAR:    return "tar";
    case KZ_FORMAT_TAR_GZ: return "tar.gz";
    case KZ_FORMAT_GZIP:   return "gzip";
    default:               return "unknown";
    }
}

enum kz_format kz_format_from_name(const char *path)
{
    if (path == NULL)
        return KZ_FORMAT_UNKNOWN;
    if (kz_ends_with_ci(path, ".zip"))
        return KZ_FORMAT_ZIP;
    if (kz_ends_with_ci(path, ".tar.gz") || kz_ends_with_ci(path, ".tgz"))
        return KZ_FORMAT_TAR_GZ;
    if (kz_ends_with_ci(path, ".tar"))
        return KZ_FORMAT_TAR;
    if (kz_ends_with_ci(path, ".gz"))
        return KZ_FORMAT_GZIP;
    return KZ_FORMAT_UNKNOWN;
}

void kz_limits_default(struct kz_limits *limits)
{
    limits->max_total_bytes = KZ_DEFAULT_MAX_TOTAL;
    limits->max_entries = KZ_DEFAULT_MAX_ENTRIES;
    limits->max_ratio = KZ_DEFAULT_MAX_RATIO;
    limits->ratio_from_bytes = KZ_DEFAULT_RATIO_FROM;
    limits->max_name_bytes = KZ_DEFAULT_MAX_NAME_BYTES;
}

void kz_open_options_default(struct kz_open_options *options)
{
    memset(options, 0, sizeof *options);
    kz_limits_default(&options->limits);
}

void kz_extract_options_default(struct kz_extract_options *options)
{
    memset(options, 0, sizeof *options);
    options->existing = KZ_EXISTING_ASK;
    options->names = KZ_NAME_RENAME;
    options->keep_folders = true;
    kz_limits_default(&options->limits);
}

void kz_create_options_default(struct kz_create_options *options)
{
    memset(options, 0, sizeof *options);
    options->format = KZ_FORMAT_UNKNOWN;
    options->level = 6;
    options->verify = true;
}

/* ------------------------------------------------------------ strings -- */

char *kz_strndup(const char *s, size_t n)
{
    char *copy = malloc(n + 1);
    if (copy != NULL) {
        memcpy(copy, s, n);
        copy[n] = '\0';
    }
    return copy;
}

char *kz_strdup(const char *s)
{
    return kz_strndup(s, strlen(s));
}

size_t kz_strlcpy(char *dest, const char *src, size_t size)
{
    size_t n = strlen(src);
    if (size > 0) {
        size_t c = n < size - 1 ? n : size - 1;
        memcpy(dest, src, c);
        dest[c] = '\0';
    }
    return n;
}

size_t kz_strlcat(char *dest, const char *src, size_t size)
{
    size_t used = strlen(dest);
    if (used >= size)
        return used + strlen(src);
    return used + kz_strlcpy(dest + used, src, size - used);
}

static char lower(char c)
{
    return c >= 'A' && c <= 'Z' ? (char)(c - 'A' + 'a') : c;
}

bool kz_equal_ci(const char *a, const char *b)
{
    while (*a != '\0' && lower(*a) == lower(*b)) {
        a++;
        b++;
    }
    return lower(*a) == lower(*b);
}

bool kz_ends_with_ci(const char *s, const char *suffix)
{
    size_t n = strlen(s), m = strlen(suffix);
    return n >= m && kz_equal_ci(s + n - m, suffix);
}

void kz_format_size(uint64_t bytes, char *out, size_t size)
{
    static const char *const units[] = { "KB", "MB", "GB", "TB" };
    if (bytes < 1000) {
        snprintf(out, size, "%lu bytes", (unsigned long)bytes);
        return;
    }
    uint64_t scaled = bytes / 100;            /* tenths of a KB (no overflow) */
    unsigned unit = 0;
    while (scaled >= 10000 && unit < 3) {
        scaled /= 1000;
        unit++;
    }
    snprintf(out, size, "%lu.%lu %s", (unsigned long)(scaled / 10), (unsigned long)(scaled % 10),
             units[unit]);
}

/* ------------------------------------------------- progress and reports -- */

bool kz_tick(const struct kz_callbacks *cb, enum kz_phase phase, const char *current,
             uint64_t done_bytes, uint64_t total_bytes, uint64_t done_entries,
             uint64_t total_entries)
{
    if (cb == NULL || cb->progress == NULL)
        return true;
    struct kz_progress p = {
        .phase = phase, .current = current,
        .done_bytes = done_bytes, .total_bytes = total_bytes,
        .done_entries = done_entries, .total_entries = total_entries,
    };
    return cb->progress(&p, cb->user);
}

void kz_report(const struct kz_callbacks *cb, enum kz_severity severity, const char *name,
               int status, const char *format, ...)
{
    if (cb == NULL || cb->report == NULL)
        return;
    char message[KZ_MESSAGE_MAX];
    va_list args;
    va_start(args, format);
    vsnprintf(message, sizeof message, format, args);
    va_end(args);
    cb->report(severity, name, status, message, cb->user);
}

/* ------------------------------------------------------ sources, readers -- */

int kz_source_read(struct kz_source *s, uint64_t offset, void *buffer, size_t size,
                   struct kz_result *r)
{
    if (offset > s->size || size > s->size - offset)
        return kz_fail(r, KZ_ERR_CORRUPT, 0, "%s: damaged or cut short (a part lies past its end)",
                       s->name);
    if (s->handle < 0) {
        memcpy(buffer, s->memory + offset, size);
        return KZ_OK;
    }
    uint8_t *p = buffer;
    while (size > 0) {
        long n = kzp_read_at(s->handle, offset, p, size);
        if (n < 0)
            return kz_fail(r, KZ_ERR_IO, (int)n, "%s: can't read it: %s", s->name,
                           kz_os_error_name((int)n));
        if (n == 0)
            return kz_fail(r, KZ_ERR_CORRUPT, 0, "%s: it got shorter while being read", s->name);
        p += n;
        offset += (uint64_t)n;
        size -= (size_t)n;
    }
    return KZ_OK;
}

int kz_reader_init(struct kz_reader *rd, struct kz_source *s, uint64_t start, uint64_t length,
                   struct kz_result *r)
{
    memset(rd, 0, sizeof *rd);
    if (start > s->size || length > s->size - start)
        return kz_fail(r, KZ_ERR_CORRUPT, 0, "%s: damaged or cut short (data past its end)",
                       s->name);
    rd->source = s;
    rd->pos = start;
    rd->end = start + length;
    rd->buffer = malloc(KZ_BUFFER);
    if (rd->buffer == NULL)
        return kz_fail(r, KZ_ERR_NO_MEMORY, 0, "out of memory");
    return KZ_OK;
}

void kz_reader_free(struct kz_reader *rd)
{
    free(rd->buffer);
    rd->buffer = NULL;
}

int kz_reader_peek(struct kz_reader *rd, const uint8_t **data, size_t *size, struct kz_result *r)
{
    if (rd->head == rd->tail && rd->pos < rd->end) {
        uint64_t left = rd->end - rd->pos;
        size_t n = left < KZ_BUFFER ? (size_t)left : KZ_BUFFER;
        int st = kz_source_read(rd->source, rd->pos, rd->buffer, n, r);
        if (st != KZ_OK)
            return st;
        rd->pos += n;
        rd->head = 0;
        rd->tail = n;
    }
    *data = rd->buffer + rd->head;
    *size = rd->tail - rd->head;
    return KZ_OK;
}

void kz_reader_consume(struct kz_reader *rd, size_t n)
{
    rd->head += n;
    rd->consumed += n;
}

int kz_reader_read_exact(struct kz_reader *rd, void *buffer, size_t size, struct kz_result *r)
{
    uint8_t *out = buffer;
    while (size > 0) {
        const uint8_t *data;
        size_t n;
        int st = kz_reader_peek(rd, &data, &n, r);
        if (st != KZ_OK)
            return st;
        if (n == 0)
            return kz_fail(r, KZ_ERR_CORRUPT, 0, "%s: damaged or cut short", rd->source->name);
        if (n > size)
            n = size;
        memcpy(out, data, n);
        kz_reader_consume(rd, n);
        out += n;
        size -= n;
    }
    return KZ_OK;
}

/* ------------------------------------------------------------ streams -- */

int kz_stream_read_exact(struct kz_stream *s, void *buffer, size_t size, bool *at_end,
                         struct kz_result *r)
{
    uint8_t *out = buffer;
    size_t done = 0;
    if (at_end != NULL)
        *at_end = false;
    while (done < size) {
        size_t got = 0;
        int st = kz_stream_read(s, out + done, size - done, &got, r);
        if (st != KZ_OK)
            return st;
        if (got == 0) {
            if (done == 0 && at_end != NULL) {
                *at_end = true;
                return KZ_OK;
            }
            return kz_fail(r, KZ_ERR_CORRUPT, 0, "damaged or cut short (the data ends early)");
        }
        done += got;
    }
    return KZ_OK;
}

int kz_stream_skip(struct kz_stream *s, uint64_t n, struct kz_result *r)
{
    uint8_t buffer[4096];
    while (n > 0) {
        size_t want = n < sizeof buffer ? (size_t)n : sizeof buffer;
        size_t got = 0;
        int st = kz_stream_read(s, buffer, want, &got, r);
        if (st != KZ_OK)
            return st;
        if (got == 0)
            return kz_fail(r, KZ_ERR_CORRUPT, 0, "damaged or cut short (the data ends early)");
        n -= got;
    }
    return KZ_OK;
}

static int raw_read(struct kz_stream *base, void *buffer, size_t size, size_t *got,
                    struct kz_result *r)
{
    struct kz_raw_stream *s = (struct kz_raw_stream *)base;
    const uint8_t *data;
    size_t n;
    *got = 0;
    int st = kz_reader_peek(s->reader, &data, &n, r);
    if (st != KZ_OK)
        return st;
    if (n > size)
        n = size;
    memcpy(buffer, data, n);
    kz_reader_consume(s->reader, n);
    *got = n;
    return KZ_OK;
}

void kz_raw_stream_init(struct kz_raw_stream *s, struct kz_reader *reader)
{
    s->base.read = raw_read;
    s->reader = reader;
}

/* The checking wrapper. */
static int checked_read(struct kz_stream *base, void *buffer, size_t size, size_t *got,
                        struct kz_result *r)
{
    struct kz_checked *c = (struct kz_checked *)base;
    *got = 0;
    if (c->done == c->size) {
        /* All that was promised came: the inner stream must end here. */
        uint8_t extra;
        size_t n = 0;
        int st = kz_stream_read(c->inner, &extra, 1, &n, r);
        if (st != KZ_OK)
            return st;
        if (n != 0)
            return kz_fail(r, KZ_ERR_CORRUPT, 0,
                           "%s: there is more data than its size says (damaged, or a zip bomb)",
                           c->name);
        if (c->have_crc && c->crc != c->expected_crc)
            return kz_fail(r, KZ_ERR_CRC, 0,
                           "%s: checksum error (CRC-32 %08x, the archive says %08x): damaged",
                           c->name, (unsigned)c->crc, (unsigned)c->expected_crc);
        return KZ_OK;
    }
    uint64_t left = c->size - c->done;
    if (size > left)
        size = (size_t)left;
    size_t n = 0;
    int st = kz_stream_read(c->inner, buffer, size, &n, r);
    if (st != KZ_OK)
        return st;
    if (n == 0)
        return kz_fail(r, KZ_ERR_CORRUPT, 0,
                       "%s: damaged or cut short (%lu of %lu bytes)", c->name,
                       (unsigned long)c->done, (unsigned long)c->size);
    if (c->have_crc)
        c->crc = crc32(c->crc, buffer, n);
    c->done += n;
    if (c->total != NULL) {
        *c->total += n;
        if (c->total_cap != 0 && *c->total > c->total_cap)
            return kz_fail(r, KZ_ERR_LIMIT, 0,
                           "%s: more than the limit of %lu bytes in all (a zip bomb?)",
                           c->name, (unsigned long)c->total_cap);
    }
    *got = n;
    return KZ_OK;
}

void kz_checked_init(struct kz_checked *c, struct kz_stream *inner, uint64_t size,
                     bool have_crc, uint32_t crc, const char *name)
{
    memset(c, 0, sizeof *c);
    c->base.read = checked_read;
    c->inner = inner;
    c->size = size;
    c->have_crc = have_crc;
    c->expected_crc = crc;
    c->name = name;
}
