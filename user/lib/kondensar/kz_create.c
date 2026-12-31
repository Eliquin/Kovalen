/*
 * kz_create.c - kz_create and kz_add: archives made from files and folders.
 *
 *   1. GATHER: walk the sources (never following a link: links are
 *      skipped with a warning), giving each file and folder its name in
 *      the archive - the source's own name and what is under it, so
 *      "/home/ana/Trip" becomes "Trip/", "Trip/day1.jpg", ... ("." gives
 *      the folder's contents). The archive being made is never taken in.
 *   2. WRITE everything to "ARCHIVE.kz-part-PID-N", a name of its own
 *      (zip, tar, tar.gz or gzip),
 *      with progress; cancel or an error deletes it.
 *   3. VERIFY (on by default): open what was written as any archive would
 *      be opened, check that it lists exactly the entries written, with
 *      their sizes (and the zip CRC-32s computed while reading the
 *      files), and test every entry's data.
 *   4. SYNC: the volume's cached data written to the disk (kzp_sync), so
 *      the archive's bytes are there before its name is; a sync that
 *      fails is an error, and the old archive stays.
 *   5. RENAME it to ARCHIVE - only now does the old one (with `replace`)
 *      go: where the file system can't replace in one step it was moved
 *      aside, and is deleted after a second sync, once the new name is on
 *      the disk.
 *
 * kz_add rewrites the archive the same way: the old entries first (a zip's
 * copied as they are, compressed data and all; a tar's read and written
 * again), minus those the new files replace, then the new ones.
 */
#include "kz_internal.h"

#define DEPTH_MAX 64

struct item {
    char    *path;                  /* on disk                               */
    char    *name;                  /* in the archive (no trailing '/')      */
    bool     folder;
    uint64_t size;
    int64_t  mtime;
    uint32_t mode;                  /* permission bits, as found (tar keeps them) */
    uint32_t crc;                   /* zip: computed while writing           */
};

struct creator {
    const struct kz_create_options *o;
    struct kz_result *r;
    struct item *items;
    size_t count, capacity;
    uint64_t total_bytes, done_bytes, last_tick;
    char out_abs[KZ_PATH_MAX];      /* the archive and its temporary file:  */
    char temp_abs[KZ_PATH_MAX];     /* "ARCHIVE.kz-part": files starting so  */
                                    /* are never taken in                    */
    bool skipped;
    uint32_t shared;                /* the group/other read bits every source
                                     * allows (0044 at most; K1250)          */
};

/* ------------------------------------------------------------------ paths -- */

/* An absolute, tidy path ("." and ".." taken out, no double slashes). */
static bool absolute(const char *path, char *out, size_t size)
{
    char joined[2 * KZ_PATH_MAX];
    if (path[0] == '/') {
        kz_strlcpy(joined, path, sizeof joined);
    } else {
        char cwd[KZ_PATH_MAX];
        if (kzp_getcwd(cwd, sizeof cwd) < 0)
            return false;
        snprintf(joined, sizeof joined, "%s/%s", cwd, path);
    }
    size_t n = 0;
    out[0] = '\0';
    const char *p = joined;
    while (*p != '\0') {
        while (*p == '/')
            p++;
        const char *start = p;
        while (*p != '\0' && *p != '/')
            p++;
        size_t len = (size_t)(p - start);
        if (len == 0 || (len == 1 && start[0] == '.'))
            continue;
        if (len == 2 && start[0] == '.' && start[1] == '.') {
            while (n > 0 && out[n - 1] != '/')
                n--;
            if (n > 0)
                n--;
            out[n] = '\0';
            continue;
        }
        if (n + 1 + len + 1 > size)
            return false;
        out[n++] = '/';
        memcpy(out + n, start, len);
        n += len;
        out[n] = '\0';
    }
    if (n == 0)
        kz_strlcpy(out, "/", size);
    return true;
}

/* ----------------------------------------------------------------- gather -- */

/*
 * NEW ARCHIVES ARE PRIVATE FIRST (K1250; audit 14 r2-lib L5). The archive
 * is created 0600 (kzp_create) and widened, just before it takes its name,
 * only to what every source allows: group or others may read it only if
 * they may read every file and folder in it, and get to each one (x on
 * every folder on the way, from "/"). The owner alone writes it, as
 * before; the old 0644 is the most it gets. Compressing 0600 files into a
 * shared folder once published them.
 */
#define SHARE_MAX 0044u

/* The read bits for group and others `mode` gives: for a folder only
 * with x as well (r alone lists it, its files stay out of reach). */
static uint32_t class_read(uint32_t mode, bool folder)
{
    uint32_t bits = mode & SHARE_MAX;
    if (folder)
        bits &= (mode & 0011u) << 2;
    return bits;
}

/* What the way to `path` (absolute) allows: x for each class on every
 * folder above it; and `path` itself, with class_read. A part that can't
 * be looked at allows nothing (the archive stays private). */
static uint32_t way_allows(const char *path)
{
    char prefix[KZ_PATH_MAX];
    uint32_t bits = SHARE_MAX;
    size_t n = strlen(path);
    if (n == 0 || n >= sizeof prefix)
        return 0;
    for (size_t i = 1; i <= n && bits != 0; i++) {
        if (i < n && path[i] != '/')
            continue;
        memcpy(prefix, path, i);
        prefix[i] = '\0';
        struct kzp_stat st;
        if (kzp_lstat(prefix, &st) < 0)
            return 0;
        if (st.type == KZP_LINK)
            return 0;                   /* (its target's rights aren't known here) */
        if (i == n)
            bits &= class_read(st.mode, st.type == KZP_FOLDER);
        else if (st.type == KZP_FOLDER)
            bits &= (st.mode & 0011u) << 2;
    }
    struct kzp_stat root;
    if (bits != 0 && (kzp_lstat("/", &root) < 0 || root.type != KZP_FOLDER))
        return 0;
    return bits & ((root.mode & 0011u) << 2);
}

static int add_item(struct creator *c, const char *path, const char *name, bool folder,
                    uint64_t size, int64_t mtime, uint32_t mode)
{
    if (c->count == c->capacity) {
        size_t capacity = c->capacity ? c->capacity * 2 : 64;
        struct item *more = realloc(c->items, capacity * sizeof *more);
        if (more == NULL)
            return kz_fail(c->r, KZ_ERR_NO_MEMORY, 0, "out of memory");
        c->items = more;
        c->capacity = capacity;
    }
    struct item *it = &c->items[c->count];
    memset(it, 0, sizeof *it);
    it->path = kz_strdup(path);
    it->name = kz_strdup(name);
    if (it->path == NULL || it->name == NULL) {
        free(it->path);
        free(it->name);
        return kz_fail(c->r, KZ_ERR_NO_MEMORY, 0, "out of memory");
    }
    it->folder = folder;
    it->size = size;
    it->mtime = mtime;
    it->mode = mode & 07777;
    c->shared &= class_read(mode, folder);
    c->count++;
    if (!folder)
        c->total_bytes += size;
    return KZ_OK;
}

/* "ARCHIVE.kz-part" or "ARCHIVE.kz-part-...": this archive's temporary file
 * (ours, or one left by an interrupted write). */
static bool is_own_temp(const struct creator *c, const char *abs)
{
    size_t n = strlen(c->temp_abs);
    return n > 0 && strncmp(abs, c->temp_abs, n) == 0 && (abs[n] == '\0' || abs[n] == '-');
}

/* The items sorted by name, for the duplicate check and kz_add's lookups:
 * O(n log n) instead of comparing every pair. c->items keeps its order
 * (the order the archive is written in); this is a separate index. A
 * merge sort (the C library here has no qsort): stable, so of two items
 * with one name the earlier source comes first. */
static void sort_items(struct item **list, struct item **spare, size_t count)
{
    for (size_t width = 1; width < count; width *= 2) {
        for (size_t low = 0; low < count; low += 2 * width) {
            size_t middle = low + width < count ? low + width : count;
            size_t high = middle + width < count ? middle + width : count;
            size_t i = low, j = middle, k = low;
            while (i < middle && j < high)
                spare[k++] = strcmp(list[j]->name, list[i]->name) < 0 ? list[j++] : list[i++];
            while (i < middle)
                spare[k++] = list[i++];
            while (j < high)
                spare[k++] = list[j++];
        }
        memcpy(list, spare, count * sizeof *list);
    }
}

static int items_by_name(struct creator *c, struct item ***out)
{
    *out = NULL;
    if (c->count == 0)
        return KZ_OK;
    struct item **sorted = calloc(c->count, sizeof *sorted);   /* calloc checks overflow */
    struct item **spare = calloc(c->count, sizeof *spare);
    if (sorted == NULL || spare == NULL) {
        free(sorted);
        free(spare);
        return kz_fail(c->r, KZ_ERR_NO_MEMORY, 0, "out of memory");
    }
    for (size_t i = 0; i < c->count; i++)
        sorted[i] = &c->items[i];
    sort_items(sorted, spare, c->count);
    free(spare);
    *out = sorted;
    return KZ_OK;
}

static bool item_named(struct item *const *sorted, size_t count, const char *name)
{
    size_t low = 0, high = count;
    while (low < high) {
        size_t middle = low + (high - low) / 2;
        int order = strcmp(sorted[middle]->name, name);
        if (order == 0)
            return true;
        if (order < 0)
            low = middle + 1;
        else
            high = middle;
    }
    return false;
}

static void skip_note(struct creator *c, const char *path, int status, const char *why)
{
    kz_report(&c->o->callbacks, KZ_WARNING, path, status, "%s", why);
    c->skipped = true;
    if (c->r != NULL)
        c->r->skipped++;
}

static int gather(struct creator *c, const char *path, const char *name, int depth)
{
    char abs[KZ_PATH_MAX];
    if (absolute(path, abs, sizeof abs) &&
        (strcmp(abs, c->out_abs) == 0 || is_own_temp(c, abs)))
        return KZ_OK;                       /* the archive itself, or its temporary */
    struct kzp_stat st;
    int err = kzp_lstat(path, &st);
    if (err < 0)
        return kz_fail(c->r, kzp_is_not_found(err) ? KZ_ERR_NOT_FOUND : KZ_ERR_IO, err,
                       "%s: %s", path, kz_os_error_name(err));
    if (!kz_tick(&c->o->callbacks, KZ_PHASE_CREATE, path, 0, 0, c->count, 0))
        return kz_fail(c->r, KZ_ERR_CANCELLED, 0, "cancelled");
    if (st.type == KZP_LINK) {
        skip_note(c, path, KZ_ERR_LINK, "a link: skipped (Kondensar doesn't store links)");
        return KZ_OK;
    }
    if (st.type == KZP_OTHER) {
        skip_note(c, path, KZ_ERR_UNSUPPORTED, "not a file or folder: skipped");
        return KZ_OK;
    }
    if (st.type == KZP_FILE)
        return name[0] != '\0' ? add_item(c, path, name, false, st.size, st.modified, st.mode)
                               : kz_fail(c->r, KZ_ERR_ARGUMENT, 0, "%s: no name", path);
    if (depth >= DEPTH_MAX)
        return kz_fail(c->r, KZ_ERR_LIMIT, 0, "%s: folders nested more than %d deep", path,
                       DEPTH_MAX);
    if (name[0] != '\0') {
        int s = add_item(c, path, name, true, 0, st.modified, st.mode);
        if (s != KZ_OK)
            return s;
    }
    int handle;
    err = kzp_dir_open(path, &handle);
    if (err < 0)
        return kz_fail(c->r, KZ_ERR_IO, err, "%s: can't list it: %s", path, kz_os_error_name(err));
    int result = KZ_OK;
    char child[KZ_COMPONENT_MAX + 1];
    int type;
    for (;;) {
        err = kzp_dir_next(handle, child, sizeof child, &type);
        if (err <= 0) {
            if (err < 0)
                result = kz_fail(c->r, KZ_ERR_IO, err, "%s: can't list it: %s", path,
                                 kz_os_error_name(err));
            break;
        }
        char child_path[KZ_PATH_MAX];
        size_t name_len = strlen(name) + 1 + strlen(child) + 1;
        char *child_name = malloc(name_len);
        if (child_name == NULL) {
            result = kz_fail(c->r, KZ_ERR_NO_MEMORY, 0, "out of memory");
            break;
        }
        snprintf(child_name, name_len, "%s%s%s", name, name[0] ? "/" : "", child);
        size_t n = (size_t)snprintf(child_path, sizeof child_path, "%s%s%s", path,
                                    path[strlen(path) - 1] == '/' ? "" : "/", child);
        if (n >= sizeof child_path)
            result = kz_fail(c->r, KZ_ERR_NAME_TOO_LONG, 0, "%s/%s: the path is too long", path,
                             child);
        else
            result = gather(c, child_path, child_name, depth + 1);
        free(child_name);
        if (result != KZ_OK)
            break;
    }
    kzp_dir_close(handle);
    return result;
}

/* The name a source gets: its last part ("." or "/": none - its contents). */
static void source_name(const char *source, char *out, size_t size)
{
    char abs[KZ_PATH_MAX];
    const char *p = source;
    if (absolute(source, abs, sizeof abs))
        p = abs;
    const char *base = strrchr(p, '/');
    base = base != NULL ? base + 1 : p;
    /* "." and "dir/." keep their contents only. */
    size_t n = strlen(source);
    while (n > 1 && source[n - 1] == '/')
        n--;
    bool dot = (n == 1 && source[0] == '.') || (n >= 2 && source[n - 1] == '.' && source[n - 2] == '/');
    kz_strlcpy(out, dot ? "" : base, size);
}

static int gather_all(struct creator *c, const char *const *sources, size_t count)
{
    for (size_t i = 0; i < count; i++) {
        char name[KZ_COMPONENT_MAX + 1], abs[KZ_PATH_MAX];
        source_name(sources[i], name, sizeof name);
        int st = gather(c, sources[i], name, 0);
        if (st != KZ_OK)
            return st;
        /* The way to it, and the source itself (a source named "" adds
         * no item of its own). */
        c->shared &= absolute(sources[i], abs, sizeof abs) ? way_allows(abs) : 0;
    }
    /* Two sources of the same name would make two entries of that name. */
    struct item **sorted;
    int st = items_by_name(c, &sorted);
    if (st != KZ_OK)
        return st;
    for (size_t i = 1; i < c->count && st == KZ_OK; i++)
        if (strcmp(sorted[i - 1]->name, sorted[i]->name) == 0)
            st = kz_fail(c->r, KZ_ERR_EXISTS, 0, "\"%s\" would be in the archive twice (%s and %s)",
                         sorted[i]->name, sorted[i - 1]->path, sorted[i]->path);
    free(sorted);
    return st;
}

static void free_items(struct creator *c)
{
    for (size_t i = 0; i < c->count; i++) {
        free(c->items[i].path);
        free(c->items[i].name);
    }
    free(c->items);
    c->items = NULL;
    c->count = c->capacity = 0;
}

/* ------------------------------------------------------------------ write -- */

/* A file on disk as a stream. */
struct file_stream {
    struct kz_source source;
    struct kz_reader reader;
    struct kz_raw_stream raw;
};

static int file_stream_open(struct file_stream *f, const struct item *it, struct kz_result *r)
{
    memset(f, 0, sizeof *f);
    f->source.handle = -1;
    f->source.name = it->path;
    /* Never through a link (audit 14 L6): gather saw a file here; one
     * swapped for a link since would bring in whatever it points at. */
    int err = kzp_open_read_nofollow(it->path, &f->source.handle, &f->source.size);
    if (err < 0)
        return kz_fail(r, kzp_is_not_found(err) ? KZ_ERR_NOT_FOUND : KZ_ERR_IO, err,
                       "%s: can't read it: %s", it->path, kz_os_error_name(err));
    int st = kz_reader_init(&f->reader, &f->source, 0, f->source.size, r);
    if (st != KZ_OK) {
        kzp_close(f->source.handle);
        return st;
    }
    kz_raw_stream_init(&f->raw, &f->reader);
    return KZ_OK;
}

static void file_stream_close(struct file_stream *f)
{
    kz_reader_free(&f->reader);
    if (f->source.handle >= 0)
        kzp_close(f->source.handle);
    f->source.handle = -1;
}

static bool create_tick(uint64_t bytes, void *context)
{
    struct creator *c = context;
    c->done_bytes += bytes;
    if (c->done_bytes - c->last_tick < KZ_PROGRESS_STEP)
        return true;
    c->last_tick = c->done_bytes;
    return kz_tick(&c->o->callbacks, KZ_PHASE_CREATE, NULL, c->done_bytes, c->total_bytes, 0, 0);
}

/* Copy a stream into a sink, counting progress. */
static int pump(struct creator *c, struct kz_stream *in, struct kz_sink *out, uint64_t *bytes,
                const char *what)
{
    uint8_t *buffer = malloc(KZ_BUFFER);
    if (buffer == NULL)
        return kz_fail(c->r, KZ_ERR_NO_MEMORY, 0, "out of memory");
    int st = KZ_OK;
    *bytes = 0;
    for (;;) {
        size_t got = 0;
        st = kz_stream_read(in, buffer, KZ_BUFFER, &got, c->r);
        if (st != KZ_OK || got == 0)
            break;
        st = kz_sink_write(out, buffer, got, c->r);
        if (st != KZ_OK)
            break;
        *bytes += got;
        if (!create_tick(got, c)) {
            st = kz_fail(c->r, KZ_ERR_CANCELLED, 0, "cancelled");
            break;
        }
    }
    free(buffer);
    (void)what;
    return st;
}

static int write_zip_items(struct creator *c, struct kz_zip_writer *w)
{
    for (size_t i = 0; i < c->count; i++) {
        struct item *it = &c->items[i];
        int st;
        if (!kz_tick(&c->o->callbacks, KZ_PHASE_CREATE, it->name, c->done_bytes, c->total_bytes,
                     i, c->count))
            return kz_fail(c->r, KZ_ERR_CANCELLED, 0, "cancelled");
        if (it->folder) {
            st = kz_zip_writer_add(w, it->name, true, 0, it->mtime, NULL, NULL, NULL, NULL, c->r);
        } else {
            struct file_stream f;
            st = file_stream_open(&f, it, c->r);
            if (st != KZ_OK)
                return st;
            st = kz_zip_writer_add(w, it->name, false, f.source.size, it->mtime, &f.raw.base,
                                   create_tick, c, &it->crc, c->r);
            it->size = f.source.size;
            file_stream_close(&f);
        }
        if (st != KZ_OK)
            return st;
        if (c->r != NULL) {
            if (it->folder)
                c->r->folders++;
            else {
                c->r->files++;
                c->r->bytes += it->size;
            }
        }
    }
    return KZ_OK;
}

/* A sink that counts what goes through it (the tar's length, for its end). */
struct counter {
    struct kz_sink base;
    struct kz_sink *out;
    uint64_t bytes;
};

static int counter_write(struct kz_sink *base, const void *data, size_t size, struct kz_result *r)
{
    struct counter *k = (struct counter *)base;
    k->bytes += size;
    return kz_sink_write(k->out, data, size, r);
}

static int write_tar_items(struct creator *c, struct kz_sink *out)
{
    for (size_t i = 0; i < c->count; i++) {
        struct item *it = &c->items[i];
        if (!kz_tick(&c->o->callbacks, KZ_PHASE_CREATE, it->name, c->done_bytes, c->total_bytes,
                     i, c->count))
            return kz_fail(c->r, KZ_ERR_CANCELLED, 0, "cancelled");
        if (it->folder) {
            struct kz_tar_out h = { it->name, '5', 0, it->mtime, it->mode, NULL };
            int st = kz_tar_write_entry(out, &h, c->r);
            if (st != KZ_OK)
                return st;
            if (c->r != NULL)
                c->r->folders++;
            continue;
        }
        struct file_stream f;
        int st = file_stream_open(&f, it, c->r);
        if (st != KZ_OK)
            return st;
        it->size = f.source.size;
        struct kz_tar_out h = { it->name, '0', it->size, it->mtime, it->mode, NULL };
        st = kz_tar_write_entry(out, &h, c->r);
        uint64_t bytes = 0;
        if (st == KZ_OK)
            st = pump(c, &f.raw.base, out, &bytes, it->path);
        if (st == KZ_OK && bytes != it->size)
            st = kz_fail(c->r, KZ_ERR_IO, 0, "%s: it changed size while being read", it->path);
        if (st == KZ_OK)
            st = kz_tar_write_padding(out, bytes, c->r);
        file_stream_close(&f);
        if (st != KZ_OK)
            return st;
        if (c->r != NULL) {
            c->r->files++;
            c->r->bytes += it->size;
        }
    }
    return KZ_OK;
}

/* ----------------------------------------------------------------- verify -- */

struct verify_cb {
    const struct kz_callbacks *outer;
};

static bool verify_progress(const struct kz_progress *p, void *user)
{
    const struct verify_cb *v = user;
    if (v->outer == NULL || v->outer->progress == NULL)
        return true;
    struct kz_progress q = *p;
    q.phase = KZ_PHASE_VERIFY;
    return v->outer->progress(&q, v->outer->user);
}

/* `expected`: the names (and sizes, CRCs) that must be there, in order,
 * after `old` entries kept from before (kz_add: NULL, checked by count). */
static int verify(struct creator *c, const char *temp, enum kz_format format, size_t old,
                  struct kz_result *r)
{
    struct verify_cb v = { &c->o->callbacks };
    struct kz_open_options oo;
    kz_open_options_default(&oo);
    oo.limits.max_total_bytes = 0;      /* our own files: no caps */
    oo.limits.max_ratio = 0;
    oo.limits.max_entries = 0;
    oo.callbacks.progress = verify_progress;
    oo.callbacks.user = &v;
    kz_archive *a;
    struct kz_result vr;
    int st = kz_open(temp, &oo, &a, &vr);
    if (st != KZ_OK)
        return kz_fail(r, st, vr.os_error, "the new archive doesn't read back: %s", vr.message);
    size_t expected = old + c->count;
    if (a->format != format || a->count != expected) {
        unsigned long found = (unsigned long)a->count;   /* read before a is freed */
        kz_close(a);
        return kz_fail(r, KZ_ERR_CORRUPT, 0,
                       "the new archive doesn't read back right (%lu entries, %lu written)",
                       found, (unsigned long)expected);
    }
    for (size_t i = 0; i < c->count; i++) {
        const struct kz_entry *e = &a->entries[old + i].pub;
        const struct item *it = &c->items[i];
        bool same = format == KZ_FORMAT_GZIP ||
                    (strcmp(e->name, it->name) == 0 &&
                     (e->type == KZ_ENTRY_FOLDER) == it->folder);
        if (same && !it->folder)
            same = e->size == it->size && (format != KZ_FORMAT_ZIP || e->crc32 == it->crc);
        if (!same) {
            kz_close(a);
            return kz_fail(r, KZ_ERR_CORRUPT, 0,
                           "the new archive doesn't read back right (at \"%s\")", it->name);
        }
    }
    struct kz_limits none = { 0 };
    struct kz_callbacks cb = { verify_progress, NULL, NULL, &v };
    st = kz_test(a, NULL, 0, &none, &cb, &vr);
    kz_close(a);
    if (st != KZ_OK)
        return kz_fail(r, st, vr.os_error, "the new archive fails its test: %s", vr.message);
    return KZ_OK;
}

/* ------------------------------------------------------------- the frame -- */

/* Leftovers next to the archive from an interrupted write (a crash or power
 * cut between writing and renaming): said, never deleted - only the user
 * knows that no other program is writing this archive just now. */
static void note_leftovers(const char *path, const struct kz_callbacks *callbacks)
{
    char folder[KZ_PATH_MAX];
    kz_strlcpy(folder, path, sizeof folder);
    char *slash = strrchr(folder, '/');
    const char *base = path;
    if (slash != NULL) {
        base = path + (slash - folder) + 1;
        if (slash == folder)
            slash[1] = '\0';
        else
            *slash = '\0';
    } else {
        kz_strlcpy(folder, ".", sizeof folder);
    }
    size_t n = strlen(base);
    int dir;
    if (n == 0 || kzp_dir_open(folder, &dir) < 0)
        return;
    char name[KZ_PATH_MAX];
    int type, reported = 0;
    while (kzp_dir_next(dir, name, sizeof name, &type) == 1 && reported < 8) {
        if (strncmp(name, base, n) != 0)
            continue;
        if (strncmp(name + n, ".kz-part-", 9) == 0 || strcmp(name + n, ".kz-part") == 0 ||
            strncmp(name + n, ".kz-old-", 8) == 0) {
            kz_report(callbacks, KZ_NOTE, name, KZ_ERR_EXISTS,
                      "left by an interrupted write; it can be deleted when nothing is "
                      "writing %s", base);
            reported++;
        }
    }
    kzp_dir_close(dir);
}

/* The temporary file: "path.kz-part-PID-N", created only if nobody has
 * that name - so two writers never share one, and nothing is deleted to
 * make room (an older "path.kz-part" or another writer's file stays). */
static int open_temp(const char *path, char *temp, size_t size, int *handle,
                     const struct kz_callbacks *callbacks, struct kz_result *r)
{
    note_leftovers(path, callbacks);
    int err = 0;
    for (unsigned attempt = 0; attempt < 100; attempt++) {
        int n = snprintf(temp, size, "%s.kz-part-%lu-%u", path, (unsigned long)kzp_pid(), attempt);
        if (n < 0 || (size_t)n >= size)
            return kz_fail(r, KZ_ERR_NAME_TOO_LONG, 0, "%s: the name is too long", path);
        err = kzp_create(temp, handle);
        if (err == 0)
            return KZ_OK;
        if (!kzp_is_exists(err))
            break;
    }
    return kz_fail(r, kz_status_from_os(err), err, "%s: can't write it: %s", temp,
                   kz_os_error_name(err));
}

/* Write the archive (old entries from `from`, then the items). */
static int write_archive(struct creator *c, int handle, const char *temp, enum kz_format format,
                         struct kz_archive *from, const bool *keep, const char *gzip_name,
                         int64_t gzip_mtime);

static int finish(struct creator *c, const char *path, const char *temp, enum kz_format format,
                  size_t old, bool replace)
{
    struct kz_result *r = c->r;
    if (c->o->verify) {
        int st = verify(c, temp, format, old, r);
        if (st != KZ_OK)
            return st;
    }
    /* On the disk before it takes the name: otherwise the rename can reach
     * the disk first (the cache writes back later, in disk order), and a
     * power cut then leaves the name over a short or empty archive. A
     * sync that fails is an error: the caller deletes the temporary file
     * and the old archive stays as it was. */
    /* Private until now (K1250): widened to what every source allows. A
     * chmod that fails leaves it private - said, not an error. */
    uint32_t mode = 0600u | (c->shared & SHARE_MAX);
    int err = mode == 0600u ? 0 : kzp_chmod(temp, mode);
    if (err < 0)
        kz_report(&c->o->callbacks, KZ_WARNING, path, kz_status_from_os(err),
                  "kept private (its owner's alone): its permissions can't be set (%s)",
                  kz_os_error_name(err));
    err = kzp_sync(temp);
    if (err < 0)
        return kz_fail(r, kz_status_from_os(err), err,
                       "%s: the new archive didn't reach the disk: %s; the old one is kept",
                       path, kz_os_error_name(err));
    struct kzp_stat st;
    if (!replace && kzp_lstat(path, &st) == 0)
        return kz_fail(r, KZ_ERR_EXISTS, 0, "%s appeared meanwhile: kept", path);
    char stranded[KZ_PATH_MAX], aside[KZ_PATH_MAX];
    err = kzp_rename(temp, path, stranded, sizeof stranded, aside, sizeof aside);
    if (err < 0 && stranded[0] != '\0')
        return kz_fail(r, kz_status_from_os(err), err,
                       "%s: can't put it in place: %s; the old archive is now %s", path,
                       kz_os_error_name(err), stranded);
    if (err < 0)
        return kz_fail(r, kz_status_from_os(err), err, "%s: can't put it in place: %s", path,
                       kz_os_error_name(err));
    /* The old archive, moved aside, deleted only once the new name is on
     * the disk: FAT frees a deleted file's clusters in a sector it writes
     * before the directory's, so a power cut in the write-back of renames
     * and deletion together could leave ARCHIVE over freed clusters. */
    if (aside[0] != '\0') {
        err = kzp_sync(path);
        if (err < 0)
            return kz_fail(r, kz_status_from_os(err), err,
                           "%s: the new archive is in place, but the disk reported an error "
                           "while storing it (%s); the old one is kept as %s", path,
                           kz_os_error_name(err), aside);
        kzp_unlink(aside);
    }
    return KZ_OK;
}

static int prepare(struct creator *c, const char *path, struct kz_result *r)
{
    char temp[KZ_PATH_MAX];
    c->shared = SHARE_MAX;              /* narrowed by every source (K1250) */
    if (!absolute(path, c->out_abs, sizeof c->out_abs) ||
        (size_t)snprintf(temp, sizeof temp, "%s.kz-part-18446744073709551615-99",
                         c->out_abs) >= sizeof temp ||
        (size_t)snprintf(temp, sizeof temp, "%s.kz-part", c->out_abs) >= sizeof temp)
        return kz_fail(r, KZ_ERR_NAME_TOO_LONG, 0, "%s: the name is too long", path);
    kz_strlcpy(c->temp_abs, temp, sizeof c->temp_abs);
    return KZ_OK;
}

int kz_create(const char *path, const char *const *sources, size_t count,
              const struct kz_create_options *options, struct kz_result *result)
{
    struct kz_result local;
    struct kz_result *r = result != NULL ? result : &local;
    kz_result_clear(r);
    struct kz_create_options defaults;
    if (options == NULL) {
        kz_create_options_default(&defaults);
        options = &defaults;
    }
    if (path == NULL || path[0] == '\0' || sources == NULL || count == 0)
        return kz_fail(r, KZ_ERR_ARGUMENT, 0, "an archive and at least one file or folder, please");
    enum kz_format format = options->format != KZ_FORMAT_UNKNOWN ? options->format
                                                                : kz_format_from_name(path);
    if (format == KZ_FORMAT_UNKNOWN)
        return kz_fail(r, KZ_ERR_ARGUMENT, 0,
                       "%s: which format? Name it .zip, .tar, .tar.gz, .tgz or .gz", path);
    struct kzp_stat st_info;
    if (kzp_lstat(path, &st_info) == 0) {
        if (st_info.type != KZP_FILE)
            return kz_fail(r, KZ_ERR_EXISTS, 0, "%s exists and is not a file", path);
        if (!options->replace)
            return kz_fail(r, KZ_ERR_EXISTS, 0, "%s already exists", path);
    }
    struct creator c;
    memset(&c, 0, sizeof c);
    c.o = options;
    c.r = r;
    int st = prepare(&c, path, r);
    /* Replacing an archive: never wider than the one replaced (K1250). */
    if (st == KZ_OK && options->replace && kzp_lstat(path, &st_info) == 0)
        c.shared &= st_info.mode & SHARE_MAX;
    if (st == KZ_OK)
        st = gather_all(&c, sources, count);
    if (st == KZ_OK && format == KZ_FORMAT_GZIP && (c.count != 1 || c.items[0].folder))
        st = kz_fail(r, KZ_ERR_ARGUMENT, 0,
                     "a .gz file holds exactly one file; use .tar.gz or .zip for more");
    if (st == KZ_OK && c.count == 0)
        st = kz_fail(r, KZ_ERR_ARGUMENT, 0, "nothing to put in the archive");
    char temp[KZ_PATH_MAX];
    int handle = -1;
    if (st == KZ_OK)
        st = open_temp(path, temp, sizeof temp, &handle, &options->callbacks, r);
    if (st == KZ_OK) {
        const char *gzip_name = NULL;
        if (format == KZ_FORMAT_GZIP) {
            const char *slash = strrchr(c.items[0].name, '/');
            gzip_name = slash ? slash + 1 : c.items[0].name;
        }
        st = write_archive(&c, handle, temp, format, NULL, NULL, gzip_name,
                           format == KZ_FORMAT_GZIP ? c.items[0].mtime : 0);
        kzp_close(handle);
        if (st == KZ_OK)
            st = finish(&c, path, temp, format, 0, options->replace);
        if (st != KZ_OK)
            kzp_unlink(temp);
    }
    free_items(&c);
    if (st == KZ_OK && c.skipped) {
        r->status = KZ_SKIPPED;
        snprintf(r->message, sizeof r->message, "%lu skipped", (unsigned long)r->skipped);
        return KZ_SKIPPED;
    }
    return st;
}

/* ---------------------------------------------------------------- writing -- */

struct copy_walk {
    struct creator *c;
    struct kz_sink *out;
    struct kz_zip_writer *zip;
};

/* kz_add, tar: an old entry read and written again - files and folders
 * with their permission bits, links as links (audit 14 M5: links were
 * dropped without a word and every mode reset). Devices, FIFOs and
 * sparse files are not selected (kz_add reports each one). */
static int copy_tar_entry(struct kz_archive *a, size_t i, struct kz_stream *data, void *context,
                          struct kz_result *r)
{
    struct copy_walk *w = context;
    const struct kz_entry *e = &a->entries[i].pub;
    if (e->type == KZ_ENTRY_FOLDER) {
        struct kz_tar_out h = { e->name, '5', 0, e->modified, e->mode, NULL };
        return kz_tar_write_entry(w->out, &h, r);
    }
    if (e->type == KZ_ENTRY_SYMLINK || e->type == KZ_ENTRY_HARDLINK) {
        if (e->link_target == NULL) {
            skip_note(w->c, e->name, KZ_ERR_LINK, "a link of the old archive without a target: "
                      "dropped");
            return KZ_OK;
        }
        struct kz_tar_out h = { e->name, e->type == KZ_ENTRY_SYMLINK ? '2' : '1', 0, e->modified,
                                e->mode, e->link_target };
        return kz_tar_write_entry(w->out, &h, r);
    }
    if (data == NULL) {
        skip_note(w->c, e->name, KZ_ERR_UNSUPPORTED, "a special file of the old archive: dropped");
        return KZ_OK;
    }
    struct kz_tar_out h = { e->name, '0', e->size, e->modified, e->mode, NULL };
    int st = kz_tar_write_entry(w->out, &h, r);
    uint64_t bytes = 0;
    if (st == KZ_OK)
        st = pump(w->c, data, w->out, &bytes, e->name);
    if (st == KZ_OK)
        st = kz_tar_write_padding(w->out, bytes, r);
    return st;
}

static int write_archive(struct creator *c, int handle, const char *temp, enum kz_format format,
                         struct kz_archive *from, const bool *keep, const char *gzip_name,
                         int64_t gzip_mtime)
{
    struct kz_result *r = c->r;
    struct kz_file_sink file;
    int st = kz_file_sink_init(&file, handle, temp, r);
    if (st != KZ_OK)
        return st;
    kz_tick(&c->o->callbacks, KZ_PHASE_CREATE, NULL, 0, c->total_bytes, 0, c->count);
    if (format == KZ_FORMAT_ZIP) {
        struct kz_zip_writer *w = kz_zip_writer_new(&file, c->o->level);
        if (w == NULL)
            st = kz_fail(r, KZ_ERR_NO_MEMORY, 0, "out of memory");
        for (size_t i = 0; st == KZ_OK && from != NULL && i < from->count; i++)
            if (keep[i])
                st = kz_zip_writer_copy(w, from, i, r);
        if (st == KZ_OK)
            st = write_zip_items(c, w);
        if (st == KZ_OK)
            st = kz_zip_writer_finish(w, r);
        kz_zip_writer_free(w);
    } else {
        struct kz_gzip_out *g = NULL;
        struct kz_sink *sink = &file.base;
        if (format != KZ_FORMAT_TAR) {
            g = kz_gzip_out_new(&file.base, c->o->level, gzip_name, gzip_mtime, r);
            if (g == NULL)
                st = r->status != KZ_OK ? r->status : KZ_ERR_NO_MEMORY;
            else
                sink = kz_gzip_out_sink(g);
        }
        if (st == KZ_OK && format == KZ_FORMAT_GZIP) {
            struct file_stream f;
            st = file_stream_open(&f, &c->items[0], r);
            uint64_t bytes = 0;
            if (st == KZ_OK) {
                st = pump(c, &f.raw.base, sink, &bytes, c->items[0].path);
                c->items[0].size = bytes;
                file_stream_close(&f);
            }
            if (st == KZ_OK) {
                r->files++;
                r->bytes += bytes;
            }
        } else if (st == KZ_OK) {
            struct counter k = { { counter_write }, sink, 0 };
            if (from != NULL) {
                struct copy_walk cw = { c, &k.base, NULL };
                struct kz_limits none = { 0 };
                st = kz_walk(from, keep, &none, NULL, copy_tar_entry, &cw, r);
            }
            if (st == KZ_OK)
                st = write_tar_items(c, &k.base);
            if (st == KZ_OK)
                st = kz_tar_write_end(&k.base, k.bytes, r);
        }
        if (st == KZ_OK && g != NULL)
            st = kz_gzip_out_finish(g, r);
        kz_gzip_out_free(g);
        if (st == KZ_OK)
            st = kz_file_sink_flush(&file, r);
    }
    kz_file_sink_free(&file);
    if (st == KZ_OK)
        kz_tick(&c->o->callbacks, KZ_PHASE_CREATE, NULL, c->done_bytes, c->total_bytes, c->count,
                c->count);
    return st;
}

int kz_add(const char *path, const char *const *sources, size_t count,
           const struct kz_create_options *options, struct kz_result *result)
{
    struct kz_result local;
    struct kz_result *r = result != NULL ? result : &local;
    kz_result_clear(r);
    struct kz_create_options defaults;
    if (options == NULL) {
        kz_create_options_default(&defaults);
        options = &defaults;
    }
    if (path == NULL || sources == NULL || count == 0)
        return kz_fail(r, KZ_ERR_ARGUMENT, 0, "an archive and at least one file or folder, please");
    struct kz_open_options oo;
    kz_open_options_default(&oo);
    kz_archive *a;
    int st = kz_open(path, &oo, &a, r);
    if (st != KZ_OK)
        return st;
    if (a->format == KZ_FORMAT_GZIP) {
        kz_close(a);
        return kz_fail(r, KZ_ERR_UNSUPPORTED, 0,
                       "%s: a .gz file holds one file; nothing can be added", path);
    }
    struct creator c;
    memset(&c, 0, sizeof c);
    c.o = options;
    c.r = r;
    st = prepare(&c, path, r);
    /* The old entries keep no wider readers than the old archive had: the
     * new one is never wider than it (K1250). */
    struct kzp_stat old_info;
    if (st == KZ_OK)
        c.shared &= kzp_lstat(path, &old_info) == 0 ? old_info.mode & SHARE_MAX : 0;
    if (st == KZ_OK)
        st = gather_all(&c, sources, count);
    struct item **sorted = NULL;
    if (st == KZ_OK)
        st = items_by_name(&c, &sorted);
    bool *keep = calloc(a->count ? a->count : 1, sizeof *keep);
    if (st == KZ_OK && keep == NULL)
        st = kz_fail(r, KZ_ERR_NO_MEMORY, 0, "out of memory");
    size_t kept = 0;
    for (size_t i = 0; st == KZ_OK && i < a->count; i++) {
        keep[i] = true;
        const struct kz_entry *e = &a->entries[i].pub;
        if (item_named(sorted, c.count, e->name)) {
            keep[i] = false;                /* replaced by the new one */
            kz_report(&options->callbacks, KZ_NOTE, e->name, KZ_ERR_EXISTS,
                      "replaced by the new file");
        }
        /* A tar's devices, FIFOs and sparse files can't be written again
         * (Kondensar writes files, folders and links): each one dropped is
         * said, and the add ends KZ_SKIPPED (audit 14 M5: they vanished
         * without a word). A zip's entries are copied as they are. */
        if (keep[i] && a->format != KZ_FORMAT_ZIP && e->type == KZ_ENTRY_OTHER) {
            keep[i] = false;
            skip_note(&c, e->name, KZ_ERR_UNSUPPORTED,
                      "a device, FIFO or sparse file of the old archive: dropped");
        }
        if (keep[i])
            kept++;
    }
    char temp[KZ_PATH_MAX];
    int handle = -1;
    if (st == KZ_OK)
        st = open_temp(path, temp, sizeof temp, &handle, &options->callbacks, r);
    if (st == KZ_OK) {
        enum kz_format format = a->format;
        st = write_archive(&c, handle, temp, format, a, keep, NULL, 0);
        kzp_close(handle);
        /* The old archive closed before the new one takes its name (a
         * file system may refuse to replace an open file). */
        kz_close(a);
        a = NULL;
        if (st == KZ_OK)
            st = finish(&c, path, temp, format, kept, true);
        if (st != KZ_OK)
            kzp_unlink(temp);
    }
    free(sorted);
    free(keep);
    kz_close(a);
    free_items(&c);
    if (st == KZ_OK && c.skipped) {
        r->status = KZ_SKIPPED;
        snprintf(r->message, sizeof r->message, "%lu skipped", (unsigned long)r->skipped);
        return KZ_SKIPPED;
    }
    return st;
}
