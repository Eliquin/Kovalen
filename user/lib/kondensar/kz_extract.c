/*
 * kz_extract.c - kz_extract: first a PLAN that checks everything, then the
 * writing.
 *
 * THE PLAN (nothing is written yet). For each selected entry:
 *   - refused, a KZ_PROBLEM: an unsafe name (kz_names.c), an encrypted or
 *     unsupported zip entry, a name the file system can't hold (with
 *     KZ_NAME_REFUSE), a path too long for Kovalen, a file of 4 GiB or more
 *     for FAT32, a link or a file where one of its folders would go;
 *   - skipped, a KZ_WARNING: links, devices, FIFOs, sparse files;
 *   - renamed, a KZ_NOTE: names fitted to the file system.
 * Then the caps (kz_check_limits) and the free space (every file rounded
 * up to whole clusters, plus one per folder). Any problem stops the
 * extraction here, unless skip_problems - "nothing was extracted" is the
 * answer a person can trust.
 *
 * THE WRITING follows the archive's order (kz_walk). A folder is made
 * part by part from the target down: each part that exists must be a real
 * folder - a link there is never followed (KZ_ERR_LINK), even one made
 * after the plan. A file is written to ".kzpart-N" beside its final
 * name, created new (never through a link), checked as it is written (its
 * size, the zip CRC-32 or the gzip checksum), given mode 0644 and only
 * then renamed to its name - replacing what was there (overwrite) or not
 * (skip, rename). On cancel or any error the partial file is deleted;
 * the files finished before stay.
 *
 * THE SYNC: each file is synced (kzp_file_sync: that file's own fsync,
 * not the whole volume's) before its rename, so its name never reaches
 * the disk over data that didn't; an old file it replaces goes in the
 * same step (kzp_rename: file_replace), or, on a file system without
 * that, is moved aside and deleted only after the folder is synced too. So a power cut at any moment leaves each name with the whole old
 * file or the whole new one, never a short or empty one (PLAN.md K250;
 * proc/safe_save_test.c cuts the power across an extraction). Once the
 * last file is in place the volume's cached data is written (kzp_sync):
 * only then is it done. A sync that fails is an error saying the files
 * may not all be on the disk.
 *
 * What a path-based system can't promise: another program of the same
 * account swapping a folder for a link between our check and our create.
 * Kovalen has no openat(); the window is one system call wide, and the
 * account could write there anyway.
 */
#include "kz_internal.h"

#define TEMP_NAME_ROOM 16                  /* "/.kzpart-NNNNNN"              */

struct extractor {
    struct kz_archive *a;
    const struct kz_extract_options *o;
    struct kz_result *r;
    char target[KZ_PATH_MAX];
    struct kzp_fs fs;
    char **paths;                   /* per entry: where it goes, or NULL    */
    bool *go;                       /* per entry: paths[i] != NULL           */
    enum kz_existing existing;      /* changes with an "... all" answer      */
    uint64_t done_bytes, total_bytes, done_entries, total_entries, last_tick;
    uint8_t *buffer;
    char temp[KZ_PATH_MAX];
    bool temp_live;
    int temp_handle;
    unsigned temp_counter;
    bool skipped;
    /* The first refused entry (for the message). */
    size_t problems;
    int first_problem;
    char first_message[KZ_MESSAGE_MAX];
};

static void problem(struct extractor *x, const char *name, int status, const char *format, ...)
    __attribute__((format(printf, 4, 5)));

static void problem(struct extractor *x, const char *name, int status, const char *format, ...)
{
    char text[KZ_MESSAGE_MAX];
    va_list args;
    va_start(args, format);
    vsnprintf(text, sizeof text, format, args);
    va_end(args);
    kz_report(&x->o->callbacks, KZ_PROBLEM, name, status, "%s", text);
    if (x->problems++ == 0) {
        x->first_problem = status;
        snprintf(x->first_message, sizeof x->first_message, "%s: %s", name, text);
    }
}

static void skipped(struct extractor *x, const char *name, int status, const char *text)
{
    kz_report(&x->o->callbacks, KZ_WARNING, name, status, "%s", text);
    x->skipped = true;
    if (x->r != NULL)
        x->r->skipped++;
}

/* "target/rel" into out; false if too long. */
static bool join(const struct extractor *x, const char *rel, char *out, size_t size)
{
    size_t n = (size_t)snprintf(out, size, "%s/%s", x->target, rel);
    return n < size;
}

/* ----------------------------------------------------------------- plan -- */

/* rel with each part fitted to the file system, in *rel. KZ_OK; KZ_SKIPPED:
 * refused and reported (*rel NULL); or an error (from kz_fail): no name is
 * ever used that didn't go through kz_name_fit. */
static int fit_path(struct extractor *x, const struct kz_entry *e, const char *clean, char **rel)
{
    *rel = NULL;
    size_t n = strlen(clean);
    /* Each part grows by at most one byte ("CON" -> "CON_") or shrinks. */
    size_t room = n * 2 + 8;
    char *out = malloc(room);
    if (out == NULL)
        return kz_fail(x->r, KZ_ERR_NO_MEMORY, 0, "out of memory");
    size_t used = 0;
    const char *p = clean;
    bool changed = false;
    const char *why = NULL;
    while (*p != '\0') {
        const char *slash = strchr(p, '/');
        size_t len = slash != NULL ? (size_t)(slash - p) : strlen(p);
        char *part = kz_strndup(p, len);
        char fitted[KZ_COMPONENT_MAX + 1];
        const char *reason = NULL;
        bool fit_changed = false;
        if (part == NULL) {
            free(out);
            return kz_fail(x->r, KZ_ERR_NO_MEMORY, 0, "out of memory");
        }
        int st = kz_name_fit(part, &x->fs, fitted, sizeof fitted, &fit_changed, &reason);
        free(part);
        if (st != KZ_OK) {
            free(out);
            return kz_fail(x->r, st, 0, "%s: %s", e->name,
                           st == KZ_ERR_NO_MEMORY ? "out of memory" : "a fitted name is too long");
        }
        if (fit_changed) {
            changed = true;
            why = reason;
        }
        size_t f = strlen(fitted);
        if (used + f + 2 > room) {          /* can't happen (see room); refuse, don't skip */
            free(out);
            return kz_fail(x->r, KZ_ERR_NAME_TOO_LONG, 0, "%s: the name is too long", e->name);
        }
        if (used > 0)
            out[used++] = '/';
        memcpy(out + used, fitted, f);
        used += f;
        p += len;
        if (*p == '/')
            p++;
    }
    out[used] = '\0';
    if (changed) {
        if (x->o->names == KZ_NAME_REFUSE) {
            problem(x, e->name, KZ_ERR_BAD_NAME, "a name this disk can't hold (%s)", why);
            free(out);
            return KZ_SKIPPED;
        }
        kz_report(&x->o->callbacks, KZ_NOTE, e->name, KZ_ERR_BAD_NAME,
                  "extracted as \"%s\": %s", out, why);
        if (x->r != NULL)
            x->r->renamed++;
    }
    *rel = out;
    return KZ_OK;
}

/* Folders on the way to rel (not rel itself) that are links or files. */
static bool way_is_clear(struct extractor *x, const struct kz_entry *e, const char *rel,
                         bool include_last)
{
    char path[KZ_PATH_MAX];
    size_t n = strlen(rel);
    for (size_t i = 0; i <= n; i++) {
        if (rel[i] != '/' && !(rel[i] == '\0' && include_last))
            continue;
        char *part = kz_strndup(rel, i);
        if (part == NULL)
            return false;
        bool ok = join(x, part, path, sizeof path);
        free(part);
        if (!ok)
            return true;                    /* reported as too long elsewhere */
        struct kzp_stat st;
        if (kzp_lstat(path, &st) < 0)
            return true;                    /* not there: made later */
        if (st.type == KZP_LINK) {
            problem(x, e->name, KZ_ERR_LINK,
                    "\"%s\" in the target folder is a link: Kondensar never follows links", path);
            return false;
        }
        if (st.type != KZP_FOLDER) {
            problem(x, e->name, KZ_ERR_EXISTS, "\"%s\" is a file, where a folder would go", path);
            return false;
        }
        if (rel[i] == '\0')
            break;
    }
    return true;
}

static int plan(struct extractor *x, const bool *selected)
{
    struct kz_archive *a = x->a;
    struct kz_result *r = x->r;
    const struct kz_extract_options *o = x->o;
    uint64_t space = 0, folders = 0;
    uint32_t block = x->fs.block_size ? x->fs.block_size : 4096;
    for (size_t i = 0; i < a->count; i++) {
        if (!selected[i])
            continue;
        const struct kz_entry *e = &a->entries[i].pub;
        if (!kz_tick(&o->callbacks, KZ_PHASE_CHECK, e->name, 0, 0, i, a->count))
            return kz_fail(r, KZ_ERR_CANCELLED, 0, "cancelled");
        bool top = false;
        kz_name_check(e->name, &top, NULL, 0);
        if (top && e->type == KZ_ENTRY_FOLDER)
            continue;                       /* "./": the target itself */
        if (e->flags & KZ_ENTRY_UNSAFE) {
            problem(x, e->name, KZ_ERR_UNSAFE_PATH, "refused: %s", a->entries[i].unsafe_why);
            continue;
        }
        if (e->flags & KZ_ENTRY_ENCRYPTED) {
            problem(x, e->name, KZ_ERR_ENCRYPTED,
                    "encrypted - Kondensar can't open encrypted zip entries");
            continue;
        }
        if (e->type == KZ_ENTRY_SYMLINK || e->type == KZ_ENTRY_HARDLINK) {
            skipped(x, e->name, KZ_ERR_LINK, "a link: skipped (Kondensar never creates links)");
            continue;
        }
        if (e->flags & KZ_ENTRY_UNSUPPORTED) {
            if (a->format == KZ_FORMAT_ZIP)
                problem(x, e->name, KZ_ERR_UNSUPPORTED,
                        "compressed with a method Kondensar doesn't have (%u)", (unsigned)e->method);
            else
                skipped(x, e->name, KZ_ERR_UNSUPPORTED, "a sparse file: skipped (not supported)");
            continue;
        }
        if (e->type == KZ_ENTRY_OTHER) {
            skipped(x, e->name, KZ_ERR_UNSUPPORTED,
                    "a device, FIFO or special file: skipped (never created)");
            continue;
        }
        if (e->type == KZ_ENTRY_FOLDER && !o->keep_folders)
            continue;
        char *clean = kz_name_clean(e->name);
        if (clean == NULL)
            return kz_fail(r, KZ_ERR_NO_MEMORY, 0, "out of memory");
        if (!o->keep_folders) {
            const char *base = strrchr(clean, '/');
            if (base != NULL) {
                char *only = kz_strdup(base + 1);
                free(clean);
                clean = only;
                if (clean == NULL)
                    return kz_fail(r, KZ_ERR_NO_MEMORY, 0, "out of memory");
            }
        }
        char *rel;
        int fit = fit_path(x, e, clean, &rel);
        free(clean);
        if (fit == KZ_SKIPPED)
            continue;                       /* refused and reported */
        if (fit != KZ_OK)
            return fit;
        char full[KZ_PATH_MAX];
        size_t room = strlen(x->target) + 1 + strlen(rel);
        const char *last = strrchr(rel, '/');
        size_t temp_room = strlen(x->target) + (last ? (size_t)(last - rel) + 1 : 0) + TEMP_NAME_ROOM;
        if (room >= KZ_PATH_MAX || temp_room >= KZ_PATH_MAX || !join(x, rel, full, sizeof full)) {
            problem(x, e->name, KZ_ERR_NAME_TOO_LONG,
                    "the path would be longer than Kovalen allows (%d characters)", KZ_PATH_MAX - 1);
            free(rel);
            continue;
        }
        if (e->type == KZ_ENTRY_FILE && x->fs.fat32 && e->size > KZ_FAT32_FILE_MAX) {
            char size[32];
            kz_format_size(e->size, size, sizeof size);
            problem(x, e->name, KZ_ERR_TOO_BIG_FOR_FS,
                    "%s: FAT32 can't hold a file of 4 GiB or more (use exFAT or ext4)", size);
            free(rel);
            continue;
        }
        if (!way_is_clear(x, e, rel, e->type == KZ_ENTRY_FOLDER)) {
            free(rel);
            continue;
        }
        if (e->type == KZ_ENTRY_FILE) {
            x->total_bytes += e->size;
            space += (e->size + block - 1) / block * block;
        } else {
            folders++;
        }
        x->total_entries++;
        x->paths[i] = rel;
        x->go[i] = true;
    }
    if (x->problems > 0 && !o->skip_problems)
        return kz_fail(r, x->first_problem, 0,
                       "%lu %s can't be extracted safely, so nothing was extracted (\"skip\" "
                       "extracts the rest). %s",
                       (unsigned long)x->problems, x->problems == 1 ? "entry" : "entries",
                       x->first_message);
    if (x->problems > 0) {
        x->skipped = true;
        if (r != NULL)
            r->skipped += x->problems;
    }
    int st = kz_check_limits(a, x->go, &o->limits, r);
    if (st != KZ_OK)
        return st;
    space += folders * block;
    if (space > x->fs.free_bytes) {
        char need[32], free_text[32];
        kz_format_size(space, need, sizeof need);
        kz_format_size(x->fs.free_bytes, free_text, sizeof free_text);
        return kz_fail(r, KZ_ERR_NO_SPACE, 0,
                       "not enough space in %s: the files need %s, %s is free", x->target, need,
                       free_text);
    }
    return KZ_OK;
}

/* ---------------------------------------------------------------- write -- */

/* Make every folder of rel (all of it if `whole`), from the target down,
 * never through a link. */
static int make_folders(struct extractor *x, const char *rel, bool whole)
{
    char path[KZ_PATH_MAX];
    size_t n = strlen(rel);
    for (size_t i = 0; i <= n; i++) {
        if (rel[i] != '/' && !(rel[i] == '\0' && whole))
            continue;
        char *part = kz_strndup(rel, i);
        if (part == NULL)
            return kz_fail(x->r, KZ_ERR_NO_MEMORY, 0, "out of memory");
        bool ok = join(x, part, path, sizeof path);
        free(part);
        if (!ok)
            return kz_fail(x->r, KZ_ERR_NAME_TOO_LONG, 0, "%s/%s: too long", x->target, rel);
        struct kzp_stat st;
        int err = kzp_lstat(path, &st);
        if (err < 0 && kzp_is_not_found(err)) {
            err = kzp_mkdir(path);
            if (err == 0) {
                kzp_chmod(path, 0755);
                if (x->r != NULL)
                    x->r->folders++;
                continue;
            }
            if (!kzp_is_exists(err))
                return kz_fail(x->r, kz_status_from_os(err), err, "%s: can't make the folder: %s",
                               path, kz_os_error_name(err));
            err = kzp_lstat(path, &st);
        }
        if (err < 0)
            return kz_fail(x->r, kz_status_from_os(err), err, "%s: %s", path,
                           kz_os_error_name(err));
        if (st.type == KZP_LINK)
            return kz_fail(x->r, KZ_ERR_LINK, 0,
                           "%s is a link: Kondensar never follows links", path);
        if (st.type != KZP_FOLDER)
            return kz_fail(x->r, KZ_ERR_EXISTS, 0, "%s is a file, where a folder would go", path);
        if (rel[i] == '\0')
            break;
    }
    return KZ_OK;
}

static void drop_temp(struct extractor *x)
{
    if (!x->temp_live)
        return;
    if (x->temp_handle >= 0)
        kzp_close(x->temp_handle);
    kzp_unlink(x->temp);
    x->temp_handle = -1;
    x->temp_live = false;
}

/* "name (2).ext" beside `path`, not yet taken; false if none. */
static bool free_name(const char *path, char *out, size_t size)
{
    const char *slash = strrchr(path, '/');
    const char *base = slash ? slash + 1 : path;
    const char *dot = strrchr(base, '.');
    if (dot == base)
        dot = NULL;                         /* ".profile" has no extension */
    size_t stem = dot ? (size_t)(dot - path) : strlen(path);
    for (unsigned k = 2; k < 1000; k++) {
        size_t n = (size_t)snprintf(out, size, "%.*s (%u)%s", (int)stem, path, k, dot ? dot : "");
        if (n >= size)
            return false;
        struct kzp_stat st;
        if (kzp_lstat(out, &st) < 0)
            return true;
    }
    return false;
}

static int write_file(struct extractor *x, size_t i, struct kz_stream *data)
{
    const struct kz_entry *e = &x->a->entries[i].pub;
    const char *rel = x->paths[i];
    struct kz_result *r = x->r;
    int st = make_folders(x, rel, false);
    if (st != KZ_OK)
        return st;
    char final[KZ_PATH_MAX];
    join(x, rel, final, sizeof final);
    struct kzp_stat st_info;
    if (kzp_lstat(final, &st_info) == 0) {
        if (st_info.type == KZP_FOLDER) {
            skipped(x, e->name, KZ_ERR_EXISTS, "a folder of that name is there: skipped");
            return KZ_OK;
        }
        enum kz_existing mode = x->existing;
        if (mode == KZ_EXISTING_ASK) {
            enum kz_answer answer = x->o->callbacks.ask_existing != NULL
                ? x->o->callbacks.ask_existing(final, e, x->o->callbacks.user)
                : KZ_ANSWER_SKIP;
            switch (answer) {
            case KZ_ANSWER_OVERWRITE_ALL: x->existing = KZ_EXISTING_OVERWRITE; /* fall through */
            case KZ_ANSWER_OVERWRITE:     mode = KZ_EXISTING_OVERWRITE; break;
            case KZ_ANSWER_RENAME_ALL:    x->existing = KZ_EXISTING_RENAME;    /* fall through */
            case KZ_ANSWER_RENAME:        mode = KZ_EXISTING_RENAME; break;
            case KZ_ANSWER_SKIP_ALL:      x->existing = KZ_EXISTING_SKIP;      /* fall through */
            case KZ_ANSWER_SKIP:          mode = KZ_EXISTING_SKIP; break;
            case KZ_ANSWER_CANCEL:
            default:
                return kz_fail(r, KZ_ERR_CANCELLED, 0, "cancelled");
            }
        }
        if (mode == KZ_EXISTING_SKIP) {
            skipped(x, e->name, KZ_ERR_EXISTS, "already there: kept, not extracted");
            return KZ_OK;
        }
        if (mode == KZ_EXISTING_RENAME) {
            char other[KZ_PATH_MAX];
            if (!free_name(final, other, sizeof other)) {
                skipped(x, e->name, KZ_ERR_EXISTS, "already there, and no free name: skipped");
                return KZ_OK;
            }
            kz_report(&x->o->callbacks, KZ_NOTE, e->name, KZ_ERR_EXISTS,
                      "already there: extracted as \"%s\"", other);
            kz_strlcpy(final, other, sizeof final);
            if (r != NULL)
                r->renamed++;
        }
    }
    /* The temporary file, beside the final one. */
    const char *slash = strrchr(final, '/');
    size_t dir = (size_t)(slash - final);
    int err = 0;
    for (unsigned attempt = 0; attempt < 100; attempt++) {
        snprintf(x->temp, sizeof x->temp, "%.*s/.kzpart-%u", (int)dir, final, ++x->temp_counter);
        err = kzp_create(x->temp, &x->temp_handle);
        if (err == 0 || !kzp_is_exists(err))
            break;
    }
    if (err < 0)
        return kz_fail(r, kz_status_from_os(err), err, "%s: can't write here: %s", final,
                       kz_os_error_name(err));
    x->temp_live = true;
    for (;;) {
        size_t got = 0;
        st = kz_stream_read(data, x->buffer, KZ_BUFFER, &got, r);
        if (st != KZ_OK)
            break;
        if (got == 0)
            break;
        err = kzp_write(x->temp_handle, x->buffer, got);
        if (err < 0) {
            st = kz_fail(r, kz_status_from_os(err), err, "%s: can't write it: %s", final,
                         kz_os_error_name(err));
            break;
        }
        x->done_bytes += got;
        if (x->done_bytes - x->last_tick >= KZ_PROGRESS_STEP) {
            x->last_tick = x->done_bytes;
            if (!kz_tick(&x->o->callbacks, KZ_PHASE_EXTRACT, e->name, x->done_bytes,
                         x->total_bytes, x->done_entries, x->total_entries)) {
                st = kz_fail(r, KZ_ERR_CANCELLED, 0, "cancelled");
                break;
            }
        }
    }
    if (st != KZ_OK) {
        drop_temp(x);
        return st;
    }
    /* On the disk before it takes its name (see THE SYNC at the top). */
    err = kzp_file_sync(x->temp_handle);
    if (err < 0) {
        drop_temp(x);
        return kz_fail(r, kz_status_from_os(err), err,
                       "%s: the disk reported an error while storing it (%s): not extracted, "
                       "and the files before it may not all be on the disk", final,
                       kz_os_error_name(err));
    }
    kzp_close(x->temp_handle);
    x->temp_handle = -1;
    /* Never executable, never set-id: whatever the archive said. */
    kzp_chmod(x->temp, 0644);
    char stranded[KZ_PATH_MAX], aside[KZ_PATH_MAX];
    err = kzp_rename(x->temp, final, stranded, sizeof stranded, aside, sizeof aside);
    if (err < 0) {
        drop_temp(x);
        if (stranded[0] != '\0')
            return kz_fail(r, kz_status_from_os(err), err,
                           "%s: can't put it in place: %s; the old file is now %s", final,
                           kz_os_error_name(err), stranded);
        return kz_fail(r, kz_status_from_os(err), err, "%s: can't put it in place: %s", final,
                       kz_os_error_name(err));
    }
    x->temp_live = false;
    /* An old file moved aside (FAT, exFAT) goes only once the new name is
     * on the disk: FAT frees a deleted file's clusters in a sector written
     * before the folder's, so deleting it in the same write-back as the
     * renames could leave the name, after a power cut, over freed
     * clusters. */
    if (aside[0] != '\0') {
        char folder[KZ_PATH_MAX];
        snprintf(folder, sizeof folder, "%.*s", (int)dir, final);
        err = kzp_sync_folder(dir > 0 ? folder : "/");
        if (err < 0)
            return kz_fail(r, kz_status_from_os(err), err,
                           "%s: extracted, but the disk reported an error while storing it "
                           "(%s); the old file is kept as %s", final, kz_os_error_name(err),
                           aside);
        kzp_unlink(aside);
    }
    if (r != NULL) {
        r->files++;
        r->bytes += e->size;
    }
    return KZ_OK;
}

static int visit(struct kz_archive *a, size_t i, struct kz_stream *data, void *context,
                 struct kz_result *r)
{
    struct extractor *x = context;
    (void)r;
    const struct kz_entry *e = &a->entries[i].pub;
    x->done_entries++;
    if (!kz_tick(&x->o->callbacks, KZ_PHASE_EXTRACT, e->name, x->done_bytes, x->total_bytes,
                 x->done_entries, x->total_entries))
        return kz_fail(x->r, KZ_ERR_CANCELLED, 0, "cancelled");
    if (e->type == KZ_ENTRY_FOLDER)
        return make_folders(x, x->paths[i], true);
    if (data == NULL)
        return kz_fail(x->r, KZ_ERR_CORRUPT, 0, "%s: no data", e->name);
    return write_file(x, i, data);
}

int kz_extract(kz_archive *a, const char *target, const size_t *indices, size_t count,
               const struct kz_extract_options *options, struct kz_result *result)
{
    struct kz_result local;
    struct kz_result *r = result != NULL ? result : &local;
    kz_result_clear(r);
    struct kz_extract_options defaults;
    if (options == NULL) {
        kz_extract_options_default(&defaults);
        options = &defaults;
    }
    if (target == NULL || target[0] == '\0')
        return kz_fail(r, KZ_ERR_ARGUMENT, 0, "no target folder given");
    struct extractor x;
    memset(&x, 0, sizeof x);
    x.a = a;
    x.o = options;
    x.r = r;
    x.existing = options->existing;
    x.temp_handle = -1;
    /* The target, without trailing slashes ("/" stays "/"). */
    size_t n = kz_strlcpy(x.target, target, sizeof x.target);
    if (n >= sizeof x.target)
        return kz_fail(r, KZ_ERR_NAME_TOO_LONG, 0, "%s: too long", target);
    while (n > 1 && x.target[n - 1] == '/')
        x.target[--n] = '\0';
    if (n == 1 && x.target[0] == '/')
        x.target[0] = '\0';                 /* so that "/" + "/" + rel works */
    int handle;
    int err = kzp_dir_open(target, &handle);
    if (err < 0)
        return kz_fail(r, kzp_is_not_found(err) ? KZ_ERR_NOT_FOUND : KZ_ERR_ARGUMENT, err,
                       "%s: not a folder Kondensar can extract into: %s", target,
                       kz_os_error_name(err));
    kzp_dir_close(handle);
    err = kzp_fs_info(target, &x.fs);
    if (err < 0)
        return kz_fail(r, KZ_ERR_IO, err, "%s: %s", target, kz_os_error_name(err));
    if (x.fs.read_only)
        return kz_fail(r, KZ_ERR_IO, 0, "%s is on a read-only disk", target);

    bool *selected = kz_select(a, indices, count, r);
    x.paths = calloc(a->count ? a->count : 1, sizeof *x.paths);
    x.go = calloc(a->count ? a->count : 1, sizeof *x.go);
    x.buffer = malloc(KZ_BUFFER);
    int st;
    if (selected == NULL)
        st = r->status;
    else if (x.paths == NULL || x.go == NULL || x.buffer == NULL)
        st = kz_fail(r, KZ_ERR_NO_MEMORY, 0, "out of memory");
    else
        st = plan(&x, selected);
    if (st == KZ_OK && !options->dry_run) {
        kz_tick(&options->callbacks, KZ_PHASE_EXTRACT, NULL, 0, x.total_bytes, 0,
                x.total_entries);
        uint64_t total = 0;
        st = kz_walk(a, x.go, &options->limits, &total, visit, &x, r);
        drop_temp(&x);
        /* Each file was synced before its rename; this writes the last
         * renames and deletions: "done" means every file is on the disk. */
        if (st == KZ_OK) {
            int err2 = kzp_sync(target);
            if (err2 < 0)
                st = kz_fail(r, kz_status_from_os(err2), err2,
                             "%s: the files were written, but the disk reported an error while "
                             "storing them (%s): they may not all be on the disk",
                             target, kz_os_error_name(err2));
        }
        if (st == KZ_OK)
            kz_tick(&options->callbacks, KZ_PHASE_EXTRACT, NULL, x.done_bytes, x.total_bytes,
                    x.done_entries, x.total_entries);
    }
    for (size_t i = 0; x.paths != NULL && i < a->count; i++)
        free(x.paths[i]);
    free(x.paths);
    free(x.go);
    free(x.buffer);
    free(selected);
    if (st == KZ_OK && x.skipped) {
        r->status = KZ_SKIPPED;
        snprintf(r->message, sizeof r->message, "%lu %s skipped", (unsigned long)r->skipped,
                 r->skipped == 1 ? "entry" : "entries");
        return KZ_SKIPPED;
    }
    return st;
}
