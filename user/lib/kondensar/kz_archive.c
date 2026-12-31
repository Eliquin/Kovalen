/*
 * kz_archive.c - opening an archive (its format told by its content), the
 * list of entries, the walk over their data, kz_test and kz_read_entry.
 *
 * TELLING FORMATS APART, by the first bytes:
 *   "PK\3\4" (or an empty zip's "PK\5\6")     zip
 *   1f 8b                                     gzip; and if what it unpacks
 *                                             to starts with a valid tar
 *                                             header, tar.gz
 *   a valid tar header in the first 512 bytes tar
 *   a zip end record in the last 64 KiB       zip (a self-extracting one)
 * The name's extension is never asked: "photos.zip" that is really a
 * tar.gz opens as a tar.gz.
 *
 * WHAT OPEN READS. A zip's central directory is its list. A tar has no
 * list: the whole file is walked once (headers only; the data is
 * skipped). A tar.gz must be unpacked to be walked - with the limits on,
 * so a gzip bomb stops at the cap, not at the end of the disk. A .gz is
 * unpacked once to learn its size (its trailer gives it only modulo 4 GiB).
 */
#include "kz_internal.h"

#define KZ_STOP 99                          /* a visitor's "done, stop early" */

int kz_archive_add_entry(struct kz_archive *a, struct kz_entry_x **out, struct kz_result *r)
{
    if (a->count == a->capacity) {
        if (a->capacity > SIZE_MAX / 2 / sizeof *a->entries)
            return kz_fail(r, KZ_ERR_LIMIT, 0, "too many archive entries");
        size_t capacity = a->capacity ? a->capacity * 2 : 64;
        struct kz_entry_x *more = realloc(a->entries, capacity * sizeof *more);
        if (more == NULL)
            return kz_fail(r, KZ_ERR_NO_MEMORY, 0, "out of memory");
        a->entries = more;
        a->capacity = capacity;
    }
    struct kz_entry_x *x = &a->entries[a->count++];
    memset(x, 0, sizeof *x);
    *out = x;
    return KZ_OK;
}

int kz_archive_count_names(struct kz_archive *a, const char *name, const char *link,
                           struct kz_result *r)
{
    uint64_t n = strlen(name) + 1 + (link != NULL ? strlen(link) + 1 : 0);
    uint64_t cap = a->options.limits.max_name_bytes;
    if (cap != 0 && (a->name_bytes > cap || n > cap - a->name_bytes))
        return kz_fail(r, KZ_ERR_LIMIT, 0,
                       "%s: the entries' names take more than %lu MiB in all (an archive made "
                       "to fill memory?)", a->name, (unsigned long)(cap >> 20));
    a->name_bytes += n;
    return KZ_OK;
}

void kz_close(kz_archive *a)
{
    if (a == NULL)
        return;
    for (size_t i = 0; i < a->count; i++) {
        free((char *)a->entries[i].pub.name);
        free((char *)a->entries[i].pub.link_target);
    }
    free(a->entries);
    if (a->source.handle >= 0)
        kzp_close(a->source.handle);
    free(a->name);
    free(a);
}

enum kz_format kz_archive_format(const kz_archive *a)
{
    return a->format;
}

size_t kz_entry_count(const kz_archive *a)
{
    return a->count;
}

const struct kz_entry *kz_entry_at(const kz_archive *a, size_t index)
{
    return index < a->count ? &a->entries[index].pub : NULL;
}

/* "./a/b/" and "a/b" are the same entry: leading "./" (as tar writes
 * them) and trailing '/' don't count. */
static const char *without_dots(const char *name, size_t *length)
{
    while (name[0] == '.' && name[1] == '/') {
        name += 2;
        while (*name == '/')
            name++;
    }
    size_t n = strlen(name);
    while (n > 1 && name[n - 1] == '/')
        n--;
    *length = n;
    return name;
}

long kz_find(const kz_archive *a, const char *name)
{
    size_t want_length;
    const char *want = without_dots(name, &want_length);
    for (size_t i = 0; i < a->count; i++) {
        size_t length;
        const char *have = without_dots(a->entries[i].pub.name, &length);
        if (length == want_length && memcmp(have, want, length) == 0)
            return (long)i;
    }
    return -1;
}

int kz_check_name(const char *name, char *why, size_t size)
{
    bool top = false;
    char reason[96] = "";
    int status = kz_name_check(name != NULL ? name : "", &top, reason, sizeof reason);
    if (why != NULL && size > 0)
        kz_strlcpy(why, status != KZ_OK ? reason : "", size);
    return status;
}

/* -------------------------------------------------------- telling formats -- */

/* Does a gzip stream unpack to something starting with a tar header? */
static bool gzip_holds_tar(struct kz_source *s)
{
    struct kz_reader rd;
    if (kz_reader_init(&rd, s, 0, s->size, NULL) != KZ_OK)
        return false;
    bool tar = false;
    struct kz_gzip_in *g = kz_gzip_in_new(&rd, NULL, s->name);
    uint8_t *block = malloc(512);
    if (g != NULL && block != NULL) {
        struct kz_result scratch;
        kz_result_clear(&scratch);
        bool at_end = false;
        if (kz_stream_read_exact(kz_gzip_in_stream(g), block, 512, &at_end, &scratch) == KZ_OK &&
            !at_end)
            tar = kz_tar_header_valid(block);
    }
    free(block);
    kz_gzip_in_free(g);
    kz_reader_free(&rd);
    return tar;
}

static enum kz_format detect(struct kz_source *s, struct kz_result *r)
{
    uint8_t head[512];
    size_t n = s->size < sizeof head ? (size_t)s->size : sizeof head;
    if (kz_source_read(s, 0, head, n, r) != KZ_OK)
        return KZ_FORMAT_UNKNOWN;
    if (n >= 4 && head[0] == 'P' && head[1] == 'K' &&
        ((head[2] == 3 && head[3] == 4) || (head[2] == 5 && head[3] == 6)))
        return KZ_FORMAT_ZIP;
    if (n >= 2 && head[0] == 0x1F && head[1] == 0x8B)
        return gzip_holds_tar(s) ? KZ_FORMAT_TAR_GZ : KZ_FORMAT_GZIP;
    if (n == 512 && kz_tar_header_valid(head))
        return KZ_FORMAT_TAR;
    if (kz_zip_probe(s, NULL) == KZ_OK)
        return KZ_FORMAT_ZIP;
    /* An empty tar: only zero blocks. */
    if (n == 512 && s->size >= 1024 && s->size % 512 == 0) {
        bool zero = true;
        for (size_t i = 0; i < n && zero; i++)
            zero = head[i] == 0;
        if (zero)
            return KZ_FORMAT_TAR;
    }
    return KZ_FORMAT_UNKNOWN;
}

/* ------------------------------------------------------------- opening -- */

struct open_walk {
    struct kz_archive *a;
    struct kz_reader *reader;       /* for progress                          */
};

static int open_tar_entry(void *context, struct kz_entry_x *x, struct kz_stream *data,
                          struct kz_result *r)
{
    (void)data;
    struct open_walk *w = context;
    struct kz_archive *a = w->a;
    const struct kz_limits *lim = &a->options.limits;
    if (lim->max_entries != 0 && a->count >= lim->max_entries)
        return kz_fail(r, KZ_ERR_LIMIT, 0, "%s: more than %lu entries (a zip bomb?)", a->name,
                       (unsigned long)lim->max_entries);
    int st = kz_archive_count_names(a, x->pub.name, x->pub.link_target, r);
    if (st != KZ_OK)
        return st;
    struct kz_entry_x *copy;
    st = kz_archive_add_entry(a, &copy, r);
    if (st != KZ_OK)
        return st;
    *copy = *x;
    copy->pub.name = kz_strdup(x->pub.name);
    copy->pub.link_target = x->pub.link_target ? kz_strdup(x->pub.link_target) : NULL;
    if (copy->pub.name == NULL || (x->pub.link_target != NULL && copy->pub.link_target == NULL))
        return kz_fail(r, KZ_ERR_NO_MEMORY, 0, "out of memory");
    if (!kz_tick(&a->options.callbacks, KZ_PHASE_OPEN, x->pub.name, w->reader->consumed,
                 a->source.size, a->count, 0))
        return kz_fail(r, KZ_ERR_CANCELLED, 0, "cancelled");
    return KZ_OK;
}

static int open_stream_format(struct kz_archive *a, struct kz_result *r)
{
    struct kz_reader rd;
    int st = kz_reader_init(&rd, &a->source, 0, a->source.size, r);
    if (st != KZ_OK)
        return st;
    struct open_walk w = { a, &rd };
    if (a->format == KZ_FORMAT_TAR) {
        struct kz_raw_stream raw;
        kz_raw_stream_init(&raw, &rd);
        st = kz_tar_walk(&raw.base, a->name, open_tar_entry, &w, r);
    } else {
        struct kz_gzip_in *g = kz_gzip_in_new(&rd, &a->options.limits, a->name);
        if (g == NULL) {
            kz_reader_free(&rd);
            return kz_fail(r, KZ_ERR_NO_MEMORY, 0, "out of memory");
        }
        if (a->format == KZ_FORMAT_TAR_GZ) {
            st = kz_tar_walk(kz_gzip_in_stream(g), a->name, open_tar_entry, &w, r);
        } else {
            /* One file: count what it unpacks to. */
            uint8_t *buffer = malloc(KZ_BUFFER);
            uint64_t total = 0;
            st = buffer != NULL ? kz_gzip_in_start(g, r)
                                : kz_fail(r, KZ_ERR_NO_MEMORY, 0, "out of memory");
            while (st == KZ_OK) {
                size_t got = 0;
                st = kz_stream_read(kz_gzip_in_stream(g), buffer, KZ_BUFFER, &got, r);
                if (st != KZ_OK || got == 0)
                    break;
                total += got;
                if (!kz_tick(&a->options.callbacks, KZ_PHASE_OPEN, NULL, rd.consumed,
                             a->source.size, 0, 1))
                    st = kz_fail(r, KZ_ERR_CANCELLED, 0, "cancelled");
            }
            free(buffer);
            struct kz_entry_x *x;
            if (st == KZ_OK)
                st = kz_archive_add_entry(a, &x, r);
            if (st == KZ_OK) {
                /* Its name: the one gzip kept (only the last part of it),
                 * else the archive's without ".gz". */
                const char *kept = kz_gzip_in_name(g);
                char *name = NULL;
                if (kept != NULL) {
                    const char *base = kept;
                    for (const char *p = kept; *p; p++)
                        if (*p == '/' || *p == '\\')
                            base = p + 1;
                    bool top;
                    if (*base != '\0' && kz_name_check(base, &top, NULL, 0) == KZ_OK)
                        name = kz_strdup(base);
                }
                if (name == NULL) {
                    const char *base = a->name;
                    for (const char *p = a->name; *p; p++)
                        if (*p == '/')
                            base = p + 1;
                    size_t n = strlen(base);
                    if (kz_ends_with_ci(base, ".gz") && n > 3) {
                        name = kz_strndup(base, n - 3);
                    } else {
                        name = malloc(n + 5);
                        if (name != NULL)
                            snprintf(name, n + 5, "%s.out", base);
                    }
                }
                if (name == NULL)
                    st = kz_fail(r, KZ_ERR_NO_MEMORY, 0, "out of memory");
                else {
                    x->pub.name = name;
                    x->pub.type = KZ_ENTRY_FILE;
                    x->pub.size = total;
                    x->pub.modified = kz_gzip_in_mtime(g);
                    x->pub.mode = 0644;
                    a->gzip_size = total;
                    if (kz_name_check(name, NULL, x->unsafe_why, sizeof x->unsafe_why) != KZ_OK)
                        x->pub.flags |= KZ_ENTRY_UNSAFE;
                }
            }
        }
        kz_gzip_in_free(g);
    }
    kz_reader_free(&rd);
    return st;
}

static int open_source(struct kz_archive *a, struct kz_result *r)
{
    if (!kz_tick(&a->options.callbacks, KZ_PHASE_OPEN, NULL, 0, a->source.size, 0, 0))
        return kz_fail(r, KZ_ERR_CANCELLED, 0, "cancelled");
    a->format = detect(&a->source, r);
    if (r != NULL && r->status != KZ_OK)
        return r->status;
    switch (a->format) {
    case KZ_FORMAT_ZIP:
        return kz_zip_read_index(a, r);
    case KZ_FORMAT_TAR:
    case KZ_FORMAT_TAR_GZ:
    case KZ_FORMAT_GZIP:
        return open_stream_format(a, r);
    default:
        return kz_fail(r, KZ_ERR_FORMAT, 0,
                       "%s: not an archive Kondensar knows (zip, tar, tar.gz or gzip)", a->name);
    }
}

static struct kz_archive *new_archive(const char *name, const struct kz_open_options *options)
{
    struct kz_archive *a = malloc(sizeof *a);
    if (a == NULL)
        return NULL;
    memset(a, 0, sizeof *a);
    a->source.handle = -1;
    a->name = kz_strdup(name != NULL ? name : "archive");
    if (a->name == NULL) {
        free(a);
        return NULL;
    }
    a->source.name = a->name;
    if (options != NULL)
        a->options = *options;
    else
        kz_open_options_default(&a->options);
    return a;
}

int kz_open(const char *path, const struct kz_open_options *options, kz_archive **out,
            struct kz_result *r)
{
    kz_result_clear(r);
    *out = NULL;
    if (path == NULL || path[0] == '\0')
        return kz_fail(r, KZ_ERR_ARGUMENT, 0, "no archive given");
    struct kz_archive *a = new_archive(path, options);
    if (a == NULL)
        return kz_fail(r, KZ_ERR_NO_MEMORY, 0, "out of memory");
    struct kzp_stat st_info;
    int err = kzp_lstat(path, &st_info);
    if (err == 0 && st_info.type == KZP_FOLDER) {
        kz_close(a);
        return kz_fail(r, KZ_ERR_ARGUMENT, 0, "%s is a folder, not an archive", path);
    }
    if (err == 0)
        err = kzp_open_read(path, &a->source.handle, &a->source.size);
    if (err < 0) {
        kz_close(a);
        return kz_fail(r, kzp_is_not_found(err) ? KZ_ERR_NOT_FOUND : KZ_ERR_IO, err,
                       "%s: can't open it: %s", path, kz_os_error_name(err));
    }
    int st = open_source(a, r);
    if (st != KZ_OK) {
        kz_close(a);
        return st;
    }
    *out = a;
    return KZ_OK;
}

int kz_open_memory(const void *data, size_t size, const char *name,
                   const struct kz_open_options *options, kz_archive **out, struct kz_result *r)
{
    kz_result_clear(r);
    *out = NULL;
    struct kz_archive *a = new_archive(name, options);
    if (a == NULL)
        return kz_fail(r, KZ_ERR_NO_MEMORY, 0, "out of memory");
    a->source.memory = data;
    a->source.size = size;
    int st = open_source(a, r);
    if (st != KZ_OK) {
        kz_close(a);
        return st;
    }
    *out = a;
    return KZ_OK;
}

/* -------------------------------------------------------------- the walk -- */

struct stream_walk {
    struct kz_archive *a;
    const bool *selected;
    size_t index;
    size_t wanted, seen;            /* selected entries, and those passed   */
    const struct kz_limits *limits;
    uint64_t *total;
    kz_visit_fn visit;
    void *context;
};

static int walk_tar_entry(void *context, struct kz_entry_x *x, struct kz_stream *data,
                          struct kz_result *r)
{
    struct stream_walk *w = context;
    size_t i = w->index++;
    if (i >= w->a->count || strcmp(w->a->entries[i].pub.name, x->pub.name) != 0)
        return kz_fail(r, KZ_ERR_CORRUPT, 0, "%s: the archive changed since it was opened",
                       w->a->name);
    if (w->selected != NULL && !w->selected[i])
        return KZ_OK;
    int st;
    if (data != NULL) {
        struct kz_checked c;
        kz_checked_init(&c, data, x->pub.size, false, 0, w->a->entries[i].pub.name);
        c.total = w->total;
        c.total_cap = w->limits != NULL ? w->limits->max_total_bytes : 0;
        st = w->visit(w->a, i, &c.base, w->context, r);
    } else {
        st = w->visit(w->a, i, NULL, w->context, r);
    }
    if (st == KZ_OK && ++w->seen == w->wanted)
        return KZ_STOP;
    return st;
}

int kz_walk(struct kz_archive *a, const bool *selected, const struct kz_limits *limits,
            uint64_t *total_out, kz_visit_fn visit, void *context, struct kz_result *r)
{
    uint64_t total_local = 0;
    uint64_t *total = total_out != NULL ? total_out : &total_local;
    size_t wanted = 0;
    for (size_t i = 0; i < a->count; i++)
        if (selected == NULL || selected[i])
            wanted++;
    if (wanted == 0)
        return KZ_OK;
    if (a->format == KZ_FORMAT_ZIP) {
        for (size_t i = 0; i < a->count; i++) {
            if (selected != NULL && !selected[i])
                continue;
            struct kz_entry_x *x = &a->entries[i];
            int st;
            if (x->pub.type != KZ_ENTRY_FILE ||
                (x->pub.flags & (KZ_ENTRY_ENCRYPTED | KZ_ENTRY_UNSUPPORTED))) {
                st = visit(a, i, NULL, context, r);
            } else {
                struct kz_zip_io *io = kz_zip_open_entry(a, i, r);
                if (io == NULL)
                    return r != NULL ? r->status : KZ_ERR_CORRUPT;
                struct kz_checked *c = (struct kz_checked *)kz_zip_io_stream(io);
                c->total = total;
                c->total_cap = limits != NULL ? limits->max_total_bytes : 0;
                st = visit(a, i, &c->base, context, r);
                kz_zip_close_entry(io);
            }
            if (st != KZ_OK)
                return st;
        }
        return KZ_OK;
    }
    struct kz_reader rd;
    int st = kz_reader_init(&rd, &a->source, 0, a->source.size, r);
    if (st != KZ_OK)
        return st;
    struct stream_walk w = { a, selected, 0, wanted, 0, limits, total, visit, context };
    struct kz_limits gzip_limits;
    if (limits != NULL)
        gzip_limits = *limits;
    else
        gzip_limits = a->options.limits;
    if (a->format == KZ_FORMAT_TAR) {
        struct kz_raw_stream raw;
        kz_raw_stream_init(&raw, &rd);
        st = kz_tar_walk(&raw.base, a->name, walk_tar_entry, &w, r);
    } else {
        struct kz_gzip_in *g = kz_gzip_in_new(&rd, &gzip_limits, a->name);
        if (g == NULL) {
            kz_reader_free(&rd);
            return kz_fail(r, KZ_ERR_NO_MEMORY, 0, "out of memory");
        }
        if (a->format == KZ_FORMAT_TAR_GZ) {
            st = kz_tar_walk(kz_gzip_in_stream(g), a->name, walk_tar_entry, &w, r);
        } else {
            struct kz_checked c;
            kz_checked_init(&c, kz_gzip_in_stream(g), a->gzip_size, false, 0,
                            a->entries[0].pub.name);
            c.total = total;
            c.total_cap = limits != NULL ? limits->max_total_bytes : 0;
            st = visit(a, 0, &c.base, context, r);
        }
        kz_gzip_in_free(g);
    }
    kz_reader_free(&rd);
    if (st == KZ_STOP)
        st = KZ_OK;
    if (st == KZ_OK && a->format != KZ_FORMAT_GZIP && w.seen < w.wanted)
        st = kz_fail(r, KZ_ERR_CORRUPT, 0, "%s: the archive changed since it was opened", a->name);
    return st;
}

/* --------------------------------------------------------------- testing -- */

struct test_walk {
    const struct kz_callbacks *cb;
    struct kz_result *r;
    uint64_t done_bytes, total_bytes;
    uint64_t done_entries, total_entries;
    uint8_t *buffer;
    int first_error;
};

/* Selected entries; a selected folder brings what is inside it. */
bool *kz_select(struct kz_archive *a, const size_t *indices, size_t count, struct kz_result *r)
{
    bool *selected = calloc(a->count ? a->count : 1, sizeof *selected);
    if (selected == NULL) {
        kz_fail(r, KZ_ERR_NO_MEMORY, 0, "out of memory");
        return NULL;
    }
    if (indices == NULL) {
        for (size_t i = 0; i < a->count; i++)
            selected[i] = true;
        return selected;
    }
    for (size_t k = 0; k < count; k++) {
        if (indices[k] >= a->count) {
            free(selected);
            kz_fail(r, KZ_ERR_NOT_FOUND, 0, "there is no entry %lu", (unsigned long)indices[k]);
            return NULL;
        }
        selected[indices[k]] = true;
        const struct kz_entry *e = &a->entries[indices[k]].pub;
        if (e->type != KZ_ENTRY_FOLDER)
            continue;
        size_t n = strlen(e->name);
        for (size_t i = 0; i < a->count; i++) {
            const char *other = a->entries[i].pub.name;
            if (strncmp(other, e->name, n) == 0 && other[n] == '/')
                selected[i] = true;
        }
    }
    return selected;
}

/* The caps on what the archive says (before anything is unpacked). */
int kz_check_limits(struct kz_archive *a, const bool *selected, const struct kz_limits *lim,
                    struct kz_result *r)
{
    uint64_t total = 0, entries = 0;
    for (size_t i = 0; i < a->count; i++) {
        if (selected != NULL && !selected[i])
            continue;
        const struct kz_entry *e = &a->entries[i].pub;
        entries++;
        if (e->type != KZ_ENTRY_FILE)
            continue;
        if (e->size > UINT64_MAX - total)   /* sizes come from the archive */
            return kz_fail(r, KZ_ERR_LIMIT, 0, "%s: the total size is too large", a->name);
        total += e->size;
        if (a->format == KZ_FORMAT_ZIP && lim->max_ratio != 0 && e->size > lim->ratio_from_bytes &&
            e->size / (e->compressed > 0 ? e->compressed : 1) > lim->max_ratio)
            return kz_fail(r, KZ_ERR_LIMIT, 0,
                           "%s: it would unpack to %lu times its size, more than the limit of %u "
                           "(a zip bomb?)", e->name,
                           (unsigned long)(e->size / (e->compressed > 0 ? e->compressed : 1)),
                           (unsigned)lim->max_ratio);
    }
    if (lim->max_entries != 0 && entries > lim->max_entries)
        return kz_fail(r, KZ_ERR_LIMIT, 0, "%s: %lu entries, more than the limit of %lu",
                       a->name, (unsigned long)entries, (unsigned long)lim->max_entries);
    if (lim->max_total_bytes != 0 && total > lim->max_total_bytes) {
        char have[32], cap[32];
        kz_format_size(total, have, sizeof have);
        kz_format_size(lim->max_total_bytes, cap, sizeof cap);
        return kz_fail(r, KZ_ERR_LIMIT, 0,
                       "%s: it would unpack to %s, more than the limit of %s (a zip bomb?)",
                       a->name, have, cap);
    }
    return KZ_OK;
}

static int test_one(struct kz_archive *a, size_t i, struct kz_stream *data, void *context,
                    struct kz_result *r)
{
    struct test_walk *t = context;
    const struct kz_entry *e = &a->entries[i].pub;
    t->done_entries++;
    if (data == NULL) {
        if (e->flags & KZ_ENTRY_ENCRYPTED) {
            kz_report(t->cb, KZ_PROBLEM, e->name, KZ_ERR_ENCRYPTED,
                      "encrypted - Kondensar can't open encrypted zip entries");
            if (t->first_error == KZ_OK) {
                t->first_error = KZ_ERR_ENCRYPTED;
                kz_fail(r, KZ_ERR_ENCRYPTED, 0, "%s: encrypted - not tested", e->name);
            }
        } else if (e->flags & KZ_ENTRY_UNSUPPORTED) {
            kz_report(t->cb, KZ_PROBLEM, e->name, KZ_ERR_UNSUPPORTED,
                      "compressed with a method Kondensar doesn't have (%u)", (unsigned)e->method);
            if (t->first_error == KZ_OK) {
                t->first_error = KZ_ERR_UNSUPPORTED;
                kz_fail(r, KZ_ERR_UNSUPPORTED, 0, "%s: compression method %u not supported",
                        e->name, (unsigned)e->method);
            }
        } else if (e->type == KZ_ENTRY_FOLDER) {
            if (r != NULL)
                r->folders++;
        }
        return KZ_OK;
    }
    for (;;) {
        size_t got = 0;
        int st = kz_stream_read(data, t->buffer, KZ_BUFFER, &got, r);
        if (st != KZ_OK) {
            /* In a zip the next entry is still readable: go on. */
            if (a->format == KZ_FORMAT_ZIP &&
                (st == KZ_ERR_CRC || st == KZ_ERR_CORRUPT)) {
                kz_report(t->cb, KZ_PROBLEM, e->name, st, "%s", r != NULL ? r->message : "");
                if (t->first_error == KZ_OK)
                    t->first_error = st;
                return KZ_OK;
            }
            return st;
        }
        if (got == 0)
            break;
        t->done_bytes += got;
        if (!kz_tick(t->cb, KZ_PHASE_TEST, e->name, t->done_bytes, t->total_bytes,
                     t->done_entries, t->total_entries))
            return kz_fail(r, KZ_ERR_CANCELLED, 0, "cancelled");
    }
    if (r != NULL) {
        r->files++;
        r->bytes += e->size;
    }
    return KZ_OK;
}

int kz_test(kz_archive *a, const size_t *indices, size_t count, const struct kz_limits *limits,
            const struct kz_callbacks *callbacks, struct kz_result *r)
{
    struct kz_result local;
    if (r == NULL)
        r = &local;
    kz_result_clear(r);
    struct kz_limits lim;
    if (limits != NULL)
        lim = *limits;
    else
        kz_limits_default(&lim);
    bool *selected = kz_select(a, indices, count, r);
    if (selected == NULL)
        return r->status;
    int st = kz_check_limits(a, selected, &lim, r);
    if (st != KZ_OK) {
        free(selected);
        return st;
    }
    struct test_walk t = { callbacks, r, 0, 0, 0, 0, malloc(KZ_BUFFER), KZ_OK };
    for (size_t i = 0; i < a->count; i++)
        if (selected[i]) {
            t.total_entries++;
            if (a->entries[i].pub.type == KZ_ENTRY_FILE)
                t.total_bytes += a->entries[i].pub.size;
        }
    if (t.buffer == NULL)
        st = kz_fail(r, KZ_ERR_NO_MEMORY, 0, "out of memory");
    else
        st = kz_walk(a, selected, &lim, NULL, test_one, &t, r);
    free(t.buffer);
    free(selected);
    if (st == KZ_OK && t.first_error != KZ_OK) {
        if (r->status == KZ_OK)
            kz_fail(r, t.first_error, 0, "%s: some entries are damaged", a->name);
        return r->status;
    }
    return st;
}

/* ------------------------------------------------------- reading one entry -- */

struct read_walk {
    uint8_t *buffer;
    size_t capacity, length;
    bool allow_partial;
};

static int read_one(struct kz_archive *a, size_t i, struct kz_stream *data, void *context,
                    struct kz_result *r)
{
    struct read_walk *w = context;
    const struct kz_entry_x *x = &a->entries[i];
    if (data == NULL) {
        if (x->pub.flags & KZ_ENTRY_ENCRYPTED)
            return kz_fail(r, KZ_ERR_ENCRYPTED, 0,
                           "%s: encrypted - Kondensar can't open encrypted zip entries",
                           x->pub.name);
        if (x->pub.flags & KZ_ENTRY_UNSUPPORTED)
            return kz_fail(r, KZ_ERR_UNSUPPORTED, 0, "%s: compression method %u not supported",
                           x->pub.name, (unsigned)x->pub.method);
        return kz_fail(r, KZ_ERR_ARGUMENT, 0, "%s: not a file", x->pub.name);
    }
    for (;;) {
        if (w->length == w->capacity) {
            if (w->allow_partial)
                return KZ_OK;
            uint8_t probe;
            size_t got = 0;
            int st = kz_stream_read(data, &probe, 1, &got, r);
            if (st != KZ_OK)
                return st;
            if (got != 0)
                return kz_fail(r, KZ_ERR_LIMIT, 0, "%s: bigger than %lu bytes", x->pub.name,
                               (unsigned long)w->capacity);
            return KZ_OK;
        }
        size_t got = 0;
        int st = kz_stream_read(data, w->buffer + w->length, w->capacity - w->length, &got, r);
        if (st != KZ_OK)
            return st;
        if (got == 0)
            return KZ_OK;
        w->length += got;
    }
}

int kz_read_entry(kz_archive *a, size_t index, void *buffer, size_t capacity, bool allow_partial,
                  size_t *length, struct kz_result *r)
{
    kz_result_clear(r);
    *length = 0;
    if (index >= a->count)
        return kz_fail(r, KZ_ERR_NOT_FOUND, 0, "there is no entry %lu", (unsigned long)index);
    bool *selected = calloc(a->count, sizeof *selected);
    if (selected == NULL)
        return kz_fail(r, KZ_ERR_NO_MEMORY, 0, "out of memory");
    selected[index] = true;
    struct read_walk w = { buffer, capacity, 0, allow_partial };
    struct kz_limits lim = a->options.limits;
    lim.max_total_bytes = 0;            /* capacity is the cap */
    int st = kz_walk(a, selected, &lim, NULL, read_one, &w, r);
    free(selected);
    *length = w.length;
    return st;
}
