/*
 * kz_codec.c - Kondensar's streams and sinks around miniz's DEFLATE engines.
 *
 * INFLATE (tinfl). tinfl decodes into a 32 KiB window that wraps around:
 * each call fills part of it, we hand that part out, and the next call
 * goes on after it (the window doubles as the back-reference history).
 * Input comes from a kz_reader without copying. When a stream is DONE,
 * tinfl gives back the bytes it had read ahead, so what follows it (a
 * gzip trailer, the next zip entry) is exactly where the reader stands.
 *
 * GZIP (RFC 1952). A member: 10 bytes of header (1f 8b 08, flags, time,
 * ...), optional extra field, name, comment and header CRC, then DEFLATE,
 * then the CRC-32 and the length (mod 2^32) of the data. Members may
 * follow one another: their data is one stream. Zero bytes after the last
 * member (tape padding) are allowed; anything else is "damaged".
 *
 * DEFLATE (tdefl) and gzip out: tdefl calls us back with compressed
 * bytes, which go straight into the next sink.
 */
#include "kz_internal.h"
#include "miniz/miniz.h"

/* ------------------------------------------------------------- inflate -- */

struct kz_inflate {
    struct kz_stream base;
    struct kz_reader *in;
    tinfl_decompressor decoder;
    uint8_t window[TINFL_LZ_DICT_SIZE];
    size_t  window_pos;             /* where tinfl writes next              */
    size_t  ready_pos, ready_len;   /* decoded, not yet handed out          */
    bool    done;
    uint64_t made;                  /* bytes made                           */
};

static int inflate_read(struct kz_stream *base, void *buffer, size_t size, size_t *got,
                        struct kz_result *r)
{
    struct kz_inflate *z = (struct kz_inflate *)base;
    uint8_t *out = buffer;
    *got = 0;
    while (*got < size) {
        if (z->ready_len > 0) {
            size_t n = size - *got < z->ready_len ? size - *got : z->ready_len;
            memcpy(out + *got, z->window + z->ready_pos, n);
            z->ready_pos += n;
            z->ready_len -= n;
            *got += n;
            continue;
        }
        if (z->done)
            break;
        const uint8_t *data;
        size_t available;
        int st = kz_reader_peek(z->in, &data, &available, r);
        if (st != KZ_OK)
            return st;
        bool more = z->in->pos < z->in->end || available > 0;
        size_t in_bytes = available;
        size_t out_bytes = TINFL_LZ_DICT_SIZE - z->window_pos;
        tinfl_status status = tinfl_decompress(&z->decoder, data, &in_bytes, z->window,
                                               z->window + z->window_pos, &out_bytes,
                                               more && z->in->pos < z->in->end
                                                   ? TINFL_FLAG_HAS_MORE_INPUT : 0);
        kz_reader_consume(z->in, in_bytes);
        z->ready_pos = z->window_pos;
        z->ready_len = out_bytes;
        z->window_pos = (z->window_pos + out_bytes) & (TINFL_LZ_DICT_SIZE - 1);
        z->made += out_bytes;
        if (status == TINFL_STATUS_DONE) {
            z->done = true;
        } else if (status < 0) {
            return kz_fail(r, KZ_ERR_CORRUPT, 0, "%s: damaged %s",
                           z->in->source->name,
                           status == TINFL_STATUS_FAILED_CANNOT_MAKE_PROGRESS
                               ? "or cut short (the compressed data ends early)"
                               : "(the compressed data is not valid DEFLATE)");
        } else if (in_bytes == 0 && out_bytes == 0 && available == 0 &&
                   z->in->pos >= z->in->end) {
            return kz_fail(r, KZ_ERR_CORRUPT, 0,
                           "%s: damaged or cut short (the compressed data ends early)",
                           z->in->source->name);
        }
    }
    return KZ_OK;
}

struct kz_inflate *kz_inflate_new(struct kz_reader *in)
{
    struct kz_inflate *z = malloc(sizeof *z);
    if (z == NULL)
        return NULL;
    memset(z, 0, sizeof *z);
    z->base.read = inflate_read;
    z->in = in;
    tinfl_init(&z->decoder);
    return z;
}

void kz_inflate_free(struct kz_inflate *z)
{
    free(z);
}

struct kz_stream *kz_inflate_stream(struct kz_inflate *z)
{
    return &z->base;
}

/* ---------------------------------------------------------------- gzip in -- */

#define GZ_FTEXT    0x01
#define GZ_FHCRC    0x02
#define GZ_FEXTRA   0x04
#define GZ_FNAME    0x08
#define GZ_FCOMMENT 0x10

struct kz_gzip_in {
    struct kz_stream base;
    struct kz_reader *in;
    struct kz_inflate *inflate;
    const char *what;
    struct kz_limits limits;
    bool     in_member;             /* between a header and its trailer      */
    bool     finished;
    bool     started;
    uint32_t crc;
    uint64_t member_bytes;
    uint64_t made;                  /* all members                           */
    char    *name;                  /* the first member's FNAME              */
    int64_t  mtime;
};

/* Read one header byte. */
static int gz_byte(struct kz_gzip_in *g, uint8_t *out, struct kz_result *r)
{
    return kz_reader_read_exact(g->in, out, 1, r);
}

static int gz_header(struct kz_gzip_in *g, bool first, struct kz_result *r)
{
    uint8_t h[10];
    int st = kz_reader_read_exact(g->in, h, sizeof h, r);
    if (st != KZ_OK)
        return st;
    if (h[0] != 0x1F || h[1] != 0x8B)
        return kz_fail(r, KZ_ERR_FORMAT, 0, "%s: not gzip data", g->what);
    if (h[2] != 8)
        return kz_fail(r, KZ_ERR_UNSUPPORTED, 0,
                       "%s: gzip compression method %u is not supported (only DEFLATE)",
                       g->what, h[2]);
    if (h[3] & 0xE0)
        return kz_fail(r, KZ_ERR_CORRUPT, 0, "%s: damaged gzip header (reserved flags set)",
                       g->what);
    uint8_t flags = h[3];
    if (first)
        g->mtime = (int64_t)kz_le32(h + 4);
    if (flags & GZ_FEXTRA) {
        uint8_t len[2];
        st = kz_reader_read_exact(g->in, len, 2, r);
        for (unsigned i = 0; st == KZ_OK && i < kz_le16(len); i++) {
            uint8_t b;
            st = gz_byte(g, &b, r);
        }
        if (st != KZ_OK)
            return st;
    }
    for (int field = 0; field < 2; field++) {
        uint8_t bit = field == 0 ? GZ_FNAME : GZ_FCOMMENT;
        if (!(flags & bit))
            continue;
        char name[KZ_COMPONENT_MAX * 4 + 1];
        size_t n = 0, total = 0;
        for (;;) {
            uint8_t b;
            st = gz_byte(g, &b, r);
            if (st != KZ_OK)
                return st;
            if (b == 0)
                break;
            if (n < sizeof name - 1)
                name[n++] = (char)b;
            if (++total > KZ_NAME_MAX)
                return kz_fail(r, KZ_ERR_CORRUPT, 0, "%s: damaged gzip header (a name with no end)",
                               g->what);
        }
        name[n] = '\0';
        if (first && field == 0 && g->name == NULL)
            g->name = kz_name_from_utf8((const uint8_t *)name, n);  /* ISO 8859-1 really */
    }
    if (flags & GZ_FHCRC) {
        uint8_t crc[2];
        st = kz_reader_read_exact(g->in, crc, 2, r);
        if (st != KZ_OK)
            return st;
    }
    if (g->inflate == NULL)
        g->inflate = kz_inflate_new(g->in);
    else {
        struct kz_reader *in = g->inflate->in;
        memset(g->inflate, 0, sizeof *g->inflate);
        g->inflate->base.read = inflate_read;
        g->inflate->in = in;
        tinfl_init(&g->inflate->decoder);
    }
    if (g->inflate == NULL)
        return kz_fail(r, KZ_ERR_NO_MEMORY, 0, "out of memory");
    g->in_member = true;
    g->crc = 0;
    g->member_bytes = 0;
    return KZ_OK;
}

int kz_gzip_in_start(struct kz_gzip_in *g, struct kz_result *r)
{
    if (g->started)
        return KZ_OK;
    g->started = true;
    return gz_header(g, true, r);
}

/* After a member's trailer: is there another member, or only padding? */
static int gz_next(struct kz_gzip_in *g, bool *another, struct kz_result *r)
{
    *another = false;
    for (;;) {
        const uint8_t *data;
        size_t n;
        int st = kz_reader_peek(g->in, &data, &n, r);
        if (st != KZ_OK)
            return st;
        if (n == 0)
            return KZ_OK;                       /* the end of the file */
        if (data[0] == 0x1F) {
            *another = true;
            return KZ_OK;
        }
        for (size_t i = 0; i < n; i++)
            if (data[i] != 0)
                return kz_fail(r, KZ_ERR_CORRUPT, 0,
                               "%s: damaged (something that is not gzip after the data)",
                               g->what);
        kz_reader_consume(g->in, n);            /* zero padding */
    }
}

static int gzip_read(struct kz_stream *base, void *buffer, size_t size, size_t *got,
                     struct kz_result *r)
{
    struct kz_gzip_in *g = (struct kz_gzip_in *)base;
    *got = 0;
    int st = kz_gzip_in_start(g, r);
    if (st != KZ_OK)
        return st;
    while (!g->finished && *got == 0) {
        if (!g->in_member) {
            bool another;
            st = gz_next(g, &another, r);
            if (st != KZ_OK)
                return st;
            if (!another) {
                g->finished = true;
                break;
            }
            st = gz_header(g, false, r);
            if (st != KZ_OK)
                return st;
        }
        size_t n = 0;
        st = kz_stream_read(&g->inflate->base, buffer, size, &n, r);
        if (st != KZ_OK)
            return st;
        if (n > 0) {
            g->crc = crc32(g->crc, buffer, n);
            g->member_bytes += n;
            g->made += n;
            *got = n;
            /* The ratio and the total, as the data comes. */
            uint64_t read = g->in->consumed > 0 ? g->in->consumed : 1;
            if (g->limits.max_total_bytes != 0 && g->made > g->limits.max_total_bytes)
                return kz_fail(r, KZ_ERR_LIMIT, 0,
                               "%s: unpacks to more than the limit of %lu bytes (a zip bomb?)",
                               g->what, (unsigned long)g->limits.max_total_bytes);
            if (g->limits.max_ratio != 0 && g->made > g->limits.ratio_from_bytes &&
                g->made / read > g->limits.max_ratio)
                return kz_fail(r, KZ_ERR_LIMIT, 0,
                               "%s: unpacks to more than %u times its size (a zip bomb?)",
                               g->what, (unsigned)g->limits.max_ratio);
            break;
        }
        /* The member's DEFLATE data ended: its trailer. */
        uint8_t trailer[8];
        st = kz_reader_read_exact(g->in, trailer, sizeof trailer, r);
        if (st != KZ_OK)
            return st;
        if (kz_le32(trailer) != g->crc)
            return kz_fail(r, KZ_ERR_CRC, 0, "%s: checksum error (CRC-32 %08x, gzip says %08x)",
                           g->what, (unsigned)g->crc, (unsigned)kz_le32(trailer));
        if (kz_le32(trailer + 4) != (uint32_t)g->member_bytes)
            return kz_fail(r, KZ_ERR_CORRUPT, 0, "%s: damaged (the length gzip gives is wrong)",
                           g->what);
        g->in_member = false;
    }
    return KZ_OK;
}

struct kz_gzip_in *kz_gzip_in_new(struct kz_reader *in, const struct kz_limits *limits,
                                  const char *what)
{
    struct kz_gzip_in *g = malloc(sizeof *g);
    if (g == NULL)
        return NULL;
    memset(g, 0, sizeof *g);
    g->base.read = gzip_read;
    g->in = in;
    g->what = what;
    if (limits != NULL)
        g->limits = *limits;
    return g;
}

void kz_gzip_in_free(struct kz_gzip_in *g)
{
    if (g == NULL)
        return;
    kz_inflate_free(g->inflate);
    free(g->name);
    free(g);
}

struct kz_stream *kz_gzip_in_stream(struct kz_gzip_in *g)
{
    return &g->base;
}

const char *kz_gzip_in_name(struct kz_gzip_in *g)
{
    return g->name;
}

int64_t kz_gzip_in_mtime(struct kz_gzip_in *g)
{
    return g->mtime;
}

/* ------------------------------------------------------------ file sink -- */

static int file_sink_write(struct kz_sink *base, const void *data, size_t size, struct kz_result *r)
{
    struct kz_file_sink *f = (struct kz_file_sink *)base;
    const uint8_t *p = data;
    while (size > 0) {
        if (f->used == KZ_BUFFER) {
            int st = kz_file_sink_flush(f, r);
            if (st != KZ_OK)
                return st;
        }
        size_t n = KZ_BUFFER - f->used < size ? KZ_BUFFER - f->used : size;
        memcpy(f->buffer + f->used, p, n);
        f->used += n;
        f->offset += n;
        p += n;
        size -= n;
    }
    return KZ_OK;
}

int kz_file_sink_init(struct kz_file_sink *f, int handle, const char *name, struct kz_result *r)
{
    memset(f, 0, sizeof *f);
    f->base.write = file_sink_write;
    f->handle = handle;
    f->name = name;
    f->buffer = malloc(KZ_BUFFER);
    if (f->buffer == NULL)
        return kz_fail(r, KZ_ERR_NO_MEMORY, 0, "out of memory");
    return KZ_OK;
}

int kz_file_sink_flush(struct kz_file_sink *f, struct kz_result *r)
{
    if (f->used == 0)
        return KZ_OK;
    int err = kzp_write(f->handle, f->buffer, f->used);
    f->used = 0;
    if (err < 0)
        return kz_fail(r, kz_status_from_os(err), err, "%s: can't write it: %s", f->name,
                       kz_os_error_name(err));
    return KZ_OK;
}

int kz_file_sink_patch(struct kz_file_sink *f, uint64_t offset, const void *data, size_t size,
                       struct kz_result *r)
{
    int st = kz_file_sink_flush(f, r);
    if (st != KZ_OK)
        return st;
    int err = kzp_seek(f->handle, offset);
    if (err == 0)
        err = kzp_write(f->handle, data, size);
    if (err == 0)
        err = kzp_seek(f->handle, f->offset);
    if (err < 0)
        return kz_fail(r, kz_status_from_os(err), err, "%s: can't write it: %s", f->name,
                       kz_os_error_name(err));
    return KZ_OK;
}

int kz_file_sink_cut(struct kz_file_sink *f, uint64_t offset, struct kz_result *r)
{
    int st = kz_file_sink_flush(f, r);
    if (st != KZ_OK)
        return st;
    int err = kzp_truncate(f->handle, offset);
    if (err == 0)
        err = kzp_seek(f->handle, offset);
    if (err < 0)
        return kz_fail(r, kz_status_from_os(err), err, "%s: can't write it: %s", f->name,
                       kz_os_error_name(err));
    f->offset = offset;
    return KZ_OK;
}

void kz_file_sink_free(struct kz_file_sink *f)
{
    free(f->buffer);
    f->buffer = NULL;
}

/* ------------------------------------------------------------- deflate -- */

struct kz_deflate {
    struct kz_sink base;
    struct kz_sink *out;
    tdefl_compressor *compressor;
    struct kz_result *result;       /* for errors from the callback          */
    int status;
    uint64_t out_bytes;
};

static mz_bool deflate_put(const void *data, int length, void *user)
{
    struct kz_deflate *d = user;
    if (d->status != KZ_OK)
        return MZ_FALSE;
    d->status = kz_sink_write(d->out, data, (size_t)length, d->result);
    d->out_bytes += (uint64_t)length;
    return d->status == KZ_OK;
}

static int deflate_run(struct kz_deflate *d, const void *data, size_t size, tdefl_flush flush,
                       struct kz_result *r)
{
    d->result = r;
    tdefl_status s = tdefl_compress_buffer(d->compressor, data, size, flush);
    if (d->status != KZ_OK)
        return d->status;
    if (s < 0)
        return kz_fail(r, KZ_ERR_IO, 0, "compressing failed");
    return KZ_OK;
}

static int deflate_write(struct kz_sink *base, const void *data, size_t size, struct kz_result *r)
{
    return deflate_run((struct kz_deflate *)base, data, size, TDEFL_NO_FLUSH, r);
}

struct kz_deflate *kz_deflate_new(struct kz_sink *out, int level)
{
    struct kz_deflate *d = malloc(sizeof *d);
    if (d == NULL)
        return NULL;
    memset(d, 0, sizeof *d);
    d->base.write = deflate_write;
    d->out = out;
    d->compressor = malloc(sizeof *d->compressor);
    if (d->compressor == NULL) {
        free(d);
        return NULL;
    }
    if (level < 0 || level > 9)
        level = 6;
    /* window_bits -15: raw DEFLATE (no zlib header). */
    mz_uint flags = tdefl_create_comp_flags_from_zip_params(level, -15, MZ_DEFAULT_STRATEGY);
    tdefl_init(d->compressor, deflate_put, d, (int)flags);
    return d;
}

struct kz_sink *kz_deflate_sink(struct kz_deflate *d)
{
    return &d->base;
}

int kz_deflate_finish(struct kz_deflate *d, struct kz_result *r)
{
    return deflate_run(d, NULL, 0, TDEFL_FINISH, r);
}

uint64_t kz_deflate_out_bytes(const struct kz_deflate *d)
{
    return d->out_bytes;
}

void kz_deflate_free(struct kz_deflate *d)
{
    if (d == NULL)
        return;
    free(d->compressor);
    free(d);
}

/* ------------------------------------------------------------- gzip out -- */

struct kz_gzip_out {
    struct kz_sink base;
    struct kz_sink *out;
    struct kz_deflate *deflate;
    uint32_t crc;
    uint64_t bytes;
};

static int gzip_out_write(struct kz_sink *base, const void *data, size_t size,
                          struct kz_result *r)
{
    struct kz_gzip_out *g = (struct kz_gzip_out *)base;
    g->crc = crc32(g->crc, data, size);
    g->bytes += size;
    return kz_sink_write(kz_deflate_sink(g->deflate), data, size, r);
}

struct kz_gzip_out *kz_gzip_out_new(struct kz_sink *out, int level, const char *name,
                                    int64_t mtime, struct kz_result *r)
{
    struct kz_gzip_out *g = malloc(sizeof *g);
    if (g == NULL) {
        kz_fail(r, KZ_ERR_NO_MEMORY, 0, "out of memory");
        return NULL;
    }
    memset(g, 0, sizeof *g);
    g->base.write = gzip_out_write;
    g->out = out;
    g->deflate = kz_deflate_new(out, level);
    if (g->deflate == NULL) {
        free(g);
        kz_fail(r, KZ_ERR_NO_MEMORY, 0, "out of memory");
        return NULL;
    }
    uint8_t h[10] = { 0x1F, 0x8B, 8, 0, 0, 0, 0, 0, 0, 3 /* Unix */ };
    if (name != NULL && name[0] != '\0')
        h[3] = GZ_FNAME;
    kz_put32(h + 4, mtime > 0 && mtime < 0xFFFFFFFFll ? (uint32_t)mtime : 0);
    h[8] = level >= 9 ? 2 : level <= 1 ? 4 : 0;
    int st = kz_sink_write(out, h, sizeof h, r);
    if (st == KZ_OK && h[3] == GZ_FNAME)
        st = kz_sink_write(out, name, strlen(name) + 1, r);
    if (st != KZ_OK) {
        kz_gzip_out_free(g);
        return NULL;
    }
    return g;
}

struct kz_sink *kz_gzip_out_sink(struct kz_gzip_out *g)
{
    return &g->base;
}

int kz_gzip_out_finish(struct kz_gzip_out *g, struct kz_result *r)
{
    int st = kz_deflate_finish(g->deflate, r);
    if (st != KZ_OK)
        return st;
    uint8_t trailer[8];
    kz_put32(trailer, g->crc);
    kz_put32(trailer + 4, (uint32_t)g->bytes);
    return kz_sink_write(g->out, trailer, sizeof trailer, r);
}

void kz_gzip_out_free(struct kz_gzip_out *g)
{
    if (g == NULL)
        return;
    kz_deflate_free(g->deflate);
    free(g);
}
