/*
 * fileops.c - the operations that change files: copy, move and delete
 * whole trees, and the checks that refuse what can't work.
 *
 * THE RULES THESE FOLLOW
 *   - Never overwrite. A copy goes to a name that doesn't exist yet
 *     (free_destination picks "x - Copy", "x (2)"...), and files are
 *     created with FILE_EXCLUSIVE, so even a file that appeared in the
 *     meantime is never replaced.
 *   - Never lose data. A move between volumes is a copy followed by a
 *     delete, and the delete only happens when EVERY file was copied.
 *     A file whose copy failed half-way is removed, so an incomplete
 *     file is never left looking like a good one.
 *   - Never stop silently. One failure doesn't stop the rest (copying 40
 *     files when one is unreadable still copies 39), and each failure is
 *     written into the op_report as a sentence for the user.
 *   - Never widen. A copy keeps the source's permissions, and is
 *     private (0600 files, 0700 folders) until its data is in, so no
 *     other account can open it on the way (audit 16, r3 M1/M2/L3).
 *   - Never act on a volume. "/" and the folders right under it are mount
 *     points: deleting /tmp recursively would empty it before the kernel
 *     refused to remove the mount point itself. They are refused up front.
 *
 * HOW TREES ARE WALKED
 * A folder is read completely (listing_load) and CLOSED before anything
 * in it is touched: the kernel refuses to delete an open folder (-EBUSY),
 * changing a folder while reading it could skip or repeat entries, and
 * an open handle per level of a deep tree could run out of handles.
 * The recursion depth is bounded: every level adds at least two
 * characters to a path of at most FILE_PATH_MAX bytes, and MAX_DEPTH is
 * checked anyway. Each level uses well under 1 KiB of stack.
 *
 * SYMBOLIC LINKS are never followed inside a tree: a link to a folder
 * above would copy or count forever, and deleting through one would
 * empty a folder that isn't in the tree at all. Deleting removes the link
 * itself; copying makes the same link at the destination - or, where the
 * destination can't hold links (FAT, exFAT), skips it and says so in the
 * report (a move then keeps the original).
 */
#include "fileops/fileops.h"

#define COPY_CHUNK  (64 * 1024)
#define MAX_DEPTH   100


/* ----------------------------------------------------------- reports -- */

void (*report_hook)(const char *line);

void report_init(struct op_report *r)
{
    memset(r, 0, sizeof *r);
}

/* A line that isn't a failure of its own (an explanation). */
void report_note(struct op_report *r, const char *text)
{
    for (int i = 0; i < REPORT_LINES; i++)
        if (r->lines[i][0] == '\0') {
            strlcpy(r->lines[i], text, REPORT_LINE_MAX);
            return;
        }
}

void report_failure(struct op_report *r, const char *verb, const char *path, int error)
{
    r->failures++;
    char line[REPORT_LINE_MAX];
    snprintf(line, sizeof line, "Couldn't %s %s: %s.", verb, path, error_name(error));
    report_note(r, line);
    if (report_hook != NULL)
        report_hook(line);
}

/* Call the progress function if it's time (or `force`). False: cancel. */
static bool progress(struct op_context *ctx, struct op_report *r, const char *verb,
                     const char *current, bool force)
{
    if (r->cancelled)
        return false;
    if (ctx == NULL || ctx->progress == NULL)
        return true;
    uint64_t now = uptime_ms();
    if (!force && now - ctx->last_call < PROGRESS_INTERVAL_MS)
        return true;
    ctx->last_call = now;
    if (!ctx->progress(ctx->context, r, verb, current)) {
        r->cancelled = true;
        return false;
    }
    return true;
}

/* Paths given to the public functions may be messy ("/tmp//a/"): make
 * them canonical once, so comparisons like path_is_within are exact. */
static int canonical(const char *path, char *out, struct op_report *r, const char *verb)
{
    int err = path_resolve("/", path, out);
    if (err < 0 && r != NULL)
        report_failure(r, verb, path, err);
    return err;
}

/* ---------------------------------------------------------- counting -- */

static int count_level(const char *path, struct tree_count *out, struct op_context *ctx,
                       int depth)
{
    if (depth > MAX_DEPTH)
        return -ENAMETOOLONG;
    struct listing l;
    int err = listing_load(&l, path);
    if (err < 0)
        return err;
    int result = 0;
    for (size_t i = 0; i < l.count && result == 0; i++) {
        const struct item *it = &l.items[i];
        if (it->kind != KIND_FOLDER) {
            out->files++;
            out->bytes += it->size;
            continue;
        }
        out->folders++;
        char child[FILE_PATH_MAX];
        result = path_join(path, item_name(&l, it), child);
        if (result == 0)
            result = count_level(child, out, ctx, depth + 1);
    }
    listing_free(&l);
    if (result == 0 && ctx != NULL && ctx->progress != NULL) {
        /* Counting a huge tree takes a while too: let the UI breathe
         * (a report is needed for the call; an empty one will do). */
        struct op_report dummy;
        report_init(&dummy);
        if (!progress(ctx, &dummy, "Counting", path, false))
            result = -EINTR;
    }
    return result;
}

int tree_count(const char *path, struct tree_count *out, struct op_context *ctx)
{
    memset(out, 0, sizeof *out);
    char p[FILE_PATH_MAX];
    int err = canonical(path, p, NULL, "count");
    if (err < 0)
        return err;
    struct file_info info;
    err = file_lstat(p, &info);                 /* a link: itself */
    if (err < 0)
        return err;
    if (info.type != FILE_TYPE_DIR) {
        out->files = 1;
        out->bytes = info.size;
        return 0;
    }
    out->folders = 1;
    return count_level(p, out, ctx, 0);
}

/* ----------------------------------------------------------- copying -- */

/* Write all of data[0..size), however the kernel splits it. */
static int write_all(int handle, const uint8_t *data, size_t size)
{
    while (size > 0) {
        long n = file_write(handle, data, size);
        if (n < 0)
            return (int)n;
        if (n == 0)
            return -EIO;                /* no progress: don't spin forever */
        data += n;
        size -= (size_t)n;
    }
    return 0;
}

/* What copy_level is asked to do beyond copying. */
#define COPY_SYNC  1u                   /* each file on the disk before it counts
                                         * as copied: a move deletes the original
                                         * next, so a power cut must not find the
                                         * copy only in a cache                   */
#define COPY_DEFAULT_MODES 2u           /* the source keeps no modes (FAT, exFAT,
                                         * NTFS: every file there says 0755 or
                                         * 0444, from where it is): copies get the
                                         * ordinary 0644 / 0755, not those        */

/* Does the volume `path` is on keep a mode per file? */
static bool keeps_modes(const char *path)
{
    struct fs_info fs;
    if (fs_info(path, &fs) < 0)
        return true;                    /* can't tell: its modes, as before */
    char type[sizeof fs.type + 1];
    snprintf(type, sizeof type, "%.*s", (int)sizeof fs.type, fs.type);
    return strncmp(type, "fat", 3) != 0 && strcmp(type, "exfat") != 0 &&
           strcmp(type, "ntfs") != 0;
}

/*
 * The mode `path` (just made by this copy) keeps, in one call beneath its
 * folder: the last part is never followed, so a link put at that name
 * meanwhile is refused (-ELOOP), never changed through. `held` >= 0: the
 * open handle of the file this copy wrote - the mode is set only while
 * the name is still that very file (FILE_BENEATH_RIGHTS: -ESTALE else),
 * as file_save does for its temporary. A volume that keeps no modes (FAT,
 * exFAT: -ENOSYS) is not an error.
 */
static int settle_mode(const char *path, int held, uint32_t mode)
{
    char parent[FILE_PATH_MAX];
    path_parent(path, parent);
    int base = file_open(parent, FILE_READ | FILE_DIRECTORY);
    if (base < 0)
        return base;
    int err;
    if (held >= 0) {
        struct file_rights rights = { mode, FILE_RIGHTS_KEEP, FILE_RIGHTS_KEEP, 0 };
        err = file_rights_beneath(base, path_name(path), held, &rights);
    } else {
        err = file_chmod_beneath(base, path_name(path), mode);
    }
    handle_close(base);
    return err == -ENOSYS ? 0 : err;
}

/*
 * One file. The copy is made PRIVATE (FILE_PRIVATE: 0600 in the step
 * that creates it, audit 16 r3 M1/M2) so no other account can open it
 * while the data goes in, and gets the source's permission bits only
 * once the data is written (a 0600 file stays 0600; a 0644 one widens to
 * 0644 at the end). The source is opened without following a link (r3
 * L13: copy_level's lstat saw a file; a link swapped in since is refused,
 * -ELOOP), and its mode is read from the open file itself.
 */
static int copy_file(const char *from, const char *to, struct op_report *r,
                     struct op_context *ctx, unsigned flags, bool *made)
{
    int in = file_open(from, FILE_READ | FILE_NOFOLLOW);
    if (in < 0) {
        report_failure(r, "read", from, in);
        return in;
    }
    struct file_info source;
    int err = file_fstat(in, &source);
    if (err == 0 && source.type != FILE_TYPE_FILE)
        err = -EINVAL;          /* swapped for something else since the lstat */
    if (err < 0) {
        handle_close(in);
        report_failure(r, "read", from, err);
        return err;
    }
    /* EXCLUSIVE: if `to` exists after all, fail rather than replace it. */
    int out = file_open(to, FILE_WRITE | FILE_CREATE | FILE_EXCLUSIVE | FILE_NOFOLLOW |
                                FILE_PRIVATE);
    if (out < 0) {
        handle_close(in);
        report_failure(r, "create", to, out);
        return out;
    }
    if (made != NULL)
        *made = true;
    /* A buffer per copy, not one for the program: the desktop copies on
     * a thread while its main loop may move something to the Trash. */
    uint8_t *copy_buffer = malloc(COPY_CHUNK);
    if (copy_buffer == NULL) {
        handle_close(in);
        handle_close(out);
        file_delete(to);
        report_failure(r, "copy", from, -ENOMEM);
        return -ENOMEM;
    }
    const char *failed_verb = "read";
    const char *failed_path = from;
    progress(ctx, r, "Copying", from, true);
    for (;;) {
        long n = file_read(in, copy_buffer, COPY_CHUNK);
        if (n < 0) {
            err = (int)n;
            break;
        }
        if (n == 0)
            break;
        err = write_all(out, copy_buffer, (size_t)n);
        if (err < 0) {
            failed_verb = "write";
            failed_path = to;
            break;
        }
        r->bytes += (uint64_t)n;
        if (!progress(ctx, r, "Copying", from, false)) {
            err = -EINTR;
            break;
        }
    }
    free(copy_buffer);
    handle_close(in);
    if (err == 0 && (flags & COPY_SYNC)) {
        err = file_sync(out);
        if (err < 0) {
            failed_verb = "write";
            failed_path = to;
        }
    }
    /* The source's permissions, through the open handle, now that the
     * data is in: never wider than the source at any moment. */
    if (err == 0) {
        err = settle_mode(to, out, (flags & COPY_DEFAULT_MODES) ? 0644u : source.mode & 0777u);
        if (err < 0) {
            failed_verb = "set the permissions of";
            failed_path = to;
        }
    }
    /* Closing writes what the filesystem still caches: its error counts. */
    int close_err = handle_close(out);
    if (err == 0 && close_err < 0) {
        err = close_err;
        failed_verb = "write";
        failed_path = to;
    }
    if (err < 0) {
        /* Don't leave a truncated copy behind. */
        file_delete(to);
        if (err != -EINTR)
            report_failure(r, failed_verb, failed_path, err);
        return err;
    }
    r->files++;
    return 0;
}

/* The link `from` made again at `to` (never what it points to). */
static int copy_link(const char *from, const char *to, struct op_report *r, bool *made)
{
    char target[FILE_PATH_MAX];
    long n = file_readlink(from, target, sizeof target);
    int err = n < 0 ? (int)n : file_symlink(target, to);
    if (err == -EPERM) {
        char line[REPORT_LINE_MAX];
        snprintf(line, sizeof line, "Skipped the link %s (to %s): the destination can't "
                 "hold links.", from, target);
        r->failures++;
        report_note(r, line);
        if (report_hook != NULL)
            report_hook(line);
        return err;
    }
    if (err < 0) {
        report_failure(r, "copy the link", from, err);
        return err;
    }
    if (made != NULL)
        *made = true;
    r->files++;
    return 0;
}

/*
 * `from` copied to `to` (a file, a link, or a folder with everything in
 * it). *made (when not NULL): set once `to` itself was created by this
 * call, so a move that gives up removes only what it made, never a
 * thing someone else put at that name.
 *
 * A folder is made private (0700, in the call that creates it) before
 * anything goes into it, and gets the source folder's mode after its
 * contents (audit 16, r3 M2 and L3):
 * a 0700 folder stays 0700, and a read-only (0500) folder can still be
 * filled. Its mode is set beneath its parent, never through a link.
 */
static int copy_level(const char *from, const char *to, struct op_report *r,
                      struct op_context *ctx, int depth, unsigned flags, bool *made)
{
    if (!progress(ctx, r, "Copying", from, false))
        return -EINTR;
    if (depth > MAX_DEPTH) {
        report_failure(r, "copy", from, -ENAMETOOLONG);
        return -ENAMETOOLONG;
    }
    struct file_info info;
    int err = file_lstat(from, &info);
    if (err < 0) {
        report_failure(r, "find", from, err);
        return err;
    }
    if (info.type == FILE_TYPE_LINK)
        return copy_link(from, to, r, made);
    if (info.type != FILE_TYPE_DIR)
        return copy_file(from, to, r, ctx, flags, made);

    /* Private while it fills: 0700 from the create on, in the same call
     * (K1459; a chmod after it left a moment at the default mode, in
     * which a program could open the folder and later list its names). */
    err = dir_create_private(to);
    if (err < 0) {
        report_failure(r, "create the folder", to, err);
        return err;
    }
    if (made != NULL)
        *made = true;
    r->folders++;
    struct listing l;
    err = listing_load(&l, from);
    if (err < 0) {
        report_failure(r, "read the folder", from, err);
        return err;
    }
    int result = 0;
    for (size_t i = 0; i < l.count && !r->cancelled; i++) {
        const char *name = item_name(&l, &l.items[i]);
        char child_from[FILE_PATH_MAX], child_to[FILE_PATH_MAX];
        err = path_join(from, name, child_from);
        if (err == 0) {
            err = path_join(to, name, child_to);
            if (err < 0)
                report_failure(r, "copy", child_from, err);     /* path too long there */
        } else {
            report_failure(r, "copy", name, err);
        }
        if (err == 0)
            err = copy_level(child_from, child_to, r, ctx, depth + 1, flags, NULL);
        if (err < 0 && result == 0)
            result = err;
    }
    listing_free(&l);
    if (r->cancelled)
        return -EINTR;
    /* The source folder's mode, once its contents are in. */
    err = settle_mode(to, -1, (flags & COPY_DEFAULT_MODES) ? 0755u : info.mode & FILE_MODE_BITS);
    if (err < 0) {
        report_failure(r, "set the permissions of", to, err);
        if (result == 0)
            result = err;
    }
    return result;
}

int copy_tree(const char *from, const char *to, struct op_report *r, struct op_context *ctx)
{
    char a[FILE_PATH_MAX], b[FILE_PATH_MAX];
    if (canonical(from, a, r, "copy") < 0 || canonical(to, b, r, "copy to") < 0)
        return -EINVAL;
    /* A folder copied into itself would copy its own copy, forever. */
    if (path_is_within(b, a)) {
        char line[REPORT_LINE_MAX];
        snprintf(line, sizeof line, "Couldn't copy %s into itself.", a);
        r->failures++;
        report_note(r, line);
        return -EINVAL;
    }
    int err = copy_level(a, b, r, ctx, 0, keeps_modes(a) ? 0 : COPY_DEFAULT_MODES, NULL);
    if (err == 0)
        r->items++;
    return err;
}

/* ---------------------------------------------------------- deleting -- */

/* One folder of tree_remove's walk. */
struct tree_walk {
    struct tree_remove *t;
    int                 base;           /* the top folder, FILE_NO_LINKS */
    const char         *top;            /* its real path, for messages   */
};

/* `rel` below the top, as a full path for a message. */
static void walk_full(const struct tree_walk *w, const char *rel, char *out)
{
    if (rel[0] == '\0')
        snprintf(out, FILE_PATH_MAX, "%s", w->top);
    else
        snprintf(out, FILE_PATH_MAX, "%s/%s", path_is_root(w->top) ? "" : w->top, rel);
}

static void walk_failure(struct tree_walk *w, const char *verb, const char *rel, int err)
{
    char full[FILE_PATH_MAX];
    walk_full(w, rel, full);
    if (w->t->failure != NULL)
        w->t->failure(w->t->arg, verb, full, err);
}

static bool walk_progress(struct tree_walk *w, const char *rel)
{
    if (w->t->cancelled)
        return false;
    if (w->t->progress == NULL)
        return true;
    char full[FILE_PATH_MAX];
    walk_full(w, rel, full);
    if (!w->t->progress(w->t->arg, full)) {
        w->t->cancelled = true;
        return false;
    }
    return true;
}

/* The names in folder `rel` (below the base): "dNAME\0" or "fNAME\0"
 * one after another into *names (malloc'ed; *used bytes). */
static int walk_list(struct tree_walk *w, const char *rel, char **names, size_t *used)
{
    *names = NULL;
    *used = 0;
    int dir = file_open_beneath(w->base, rel[0] != '\0' ? rel : ".",
                                FILE_READ | FILE_DIRECTORY | FILE_NOFOLLOW);
    if (dir < 0)
        return dir;
    struct file_entry entry;
    size_t capacity = 0;
    int r;
    while ((r = dir_read(dir, &entry)) == 1) {
        entry.name[FILE_NAME_MAX - 1] = '\0';
        size_t length = strlen(entry.name) + 2;     /* type + name + '\0' */
        if (length == 2)
            continue;
        if (*used + length > capacity) {
            size_t bigger = capacity != 0 ? capacity * 2 : 1024;
            while (bigger < *used + length)
                bigger *= 2;
            char *grown = realloc(*names, bigger);
            if (grown == NULL) {
                r = -ENOMEM;
                break;
            }
            *names = grown;
            capacity = bigger;
        }
        (*names)[*used] = entry.type == FILE_TYPE_DIR ? 'd' : 'f';
        memcpy(*names + *used + 1, entry.name, length - 1);
        *used += length;
    }
    handle_close(dir);
    if (r < 0) {
        free(*names);
        *names = NULL;
        *used = 0;
    }
    return r < 0 ? r : 0;
}

/* Everything in folder `rel`, then the folder itself unless it is the
 * top (tree_remove deletes that by its path, once the base is closed). */
static int walk_level(struct tree_walk *w, const char *rel, int depth)
{
    if (!walk_progress(w, rel))
        return -EINTR;
    if (depth > w->t->max_depth) {
        walk_failure(w, "delete", rel, -ENAMETOOLONG);
        return -ENAMETOOLONG;
    }
    char *names;
    size_t used;
    int err = walk_list(w, rel, &names, &used);
    if (err < 0) {
        walk_failure(w, err == -EXDEV ? "delete (another volume is mounted there)"
                                      : "read the folder", rel, err);
        return err;
    }
    int result = 0;
    for (size_t at = 0; at < used && !w->t->cancelled; at += strlen(names + at + 1) + 2) {
        const char *name = names + at + 1;
        char child[FILE_PATH_MAX];
        if ((size_t)snprintf(child, sizeof child, "%s%s%s", rel, rel[0] != '\0' ? "/" : "",
                             name) >= sizeof child) {
            walk_failure(w, "delete", rel, -ENAMETOOLONG);
            err = -ENAMETOOLONG;
        } else if (names[at] == 'd') {
            err = walk_level(w, child, depth + 1);
        } else if (!walk_progress(w, child)) {
            err = -EINTR;
        } else {
            err = file_delete_beneath(w->base, child);
            if (err < 0)
                walk_failure(w, "delete", child, err);
            else
                w->t->files++;
        }
        if (err < 0 && result == 0)
            result = err;
    }
    free(names);
    if (w->t->cancelled)
        return -EINTR;
    /* Something inside couldn't go: the folder isn't empty, and that is
     * reported already. */
    if (result < 0 || rel[0] == '\0')
        return result;
    err = dir_delete_beneath(w->base, rel);
    if (err < 0) {
        walk_failure(w, "delete the folder", rel, err);
        return err;
    }
    w->t->folders++;
    return 0;
}

int tree_remove(const char *path, struct tree_remove *t)
{
    struct tree_walk w = { .t = t, .top = path };
    t->files = t->folders = 0;
    t->cancelled = false;
    if (t->max_depth <= 0)
        t->max_depth = MAX_DEPTH;
    w.base = file_open(path, FILE_READ | FILE_DIRECTORY | FILE_NOFOLLOW | FILE_NO_LINKS);
    if (w.base < 0) {
        walk_failure(&w, "read the folder", "", w.base);
        return w.base;
    }
    int err = walk_level(&w, "", 0);
    handle_close(w.base);
    if (err < 0)
        return err;
    err = dir_delete(path);
    if (err < 0) {
        walk_failure(&w, "delete the folder", "", err);
        return err;
    }
    t->folders++;
    return 0;
}

int tree_remove_beneath(int parent, const char *name, const char *shown, struct tree_remove *t)
{
    struct tree_walk w = { .t = t, .top = shown };
    t->files = t->folders = 0;
    t->cancelled = false;
    if (t->max_depth <= 0)
        t->max_depth = MAX_DEPTH;
    /* Looked up beneath `parent`: with `parent` opened FILE_NO_LINKS, a
     * link anywhere on `name` is refused (-ELOOP), not only at its end. */
    w.base = file_open_beneath(parent, name,
                               FILE_READ | FILE_DIRECTORY | FILE_NOFOLLOW | FILE_NO_LINKS);
    if (w.base < 0) {
        walk_failure(&w, "read the folder", "", w.base);
        return w.base;
    }
    int err = walk_level(&w, "", 0);
    handle_close(w.base);
    if (err < 0)
        return err;
    err = dir_delete_beneath(parent, name);
    if (err < 0) {
        walk_failure(&w, "delete the folder", "", err);
        return err;
    }
    t->folders++;
    return 0;
}

/* delete_tree's report and progress, for tree_remove's calls. */
struct delete_state {
    struct op_report  *r;
    struct op_context *ctx;
};

static bool delete_progress(void *arg, const char *path)
{
    struct delete_state *d = arg;
    return progress(d->ctx, d->r, "Deleting", path, false);
}

static void delete_failure(void *arg, const char *verb, const char *path, int err)
{
    struct delete_state *d = arg;
    report_failure(d->r, verb, path, err);
}

int delete_tree(const char *path, struct op_report *r, struct op_context *ctx)
{
    char p[FILE_PATH_MAX];
    if (canonical(path, p, r, "delete") < 0)
        return -EINVAL;
    /* The real path (review r3, finding 4): what is checked is what goes. */
    int err = path_real(p, p);
    if (err < 0) {
        report_failure(r, "delete", path, err);
        return err;
    }
    if (path_is_root(p) || path_is_top_level(p)) {
        char line[REPORT_LINE_MAX];
        snprintf(line, sizeof line, "%s is a volume: it can't be deleted.", p);
        r->failures++;
        report_note(r, line);
        return -EBUSY;
    }
    if (!progress(ctx, r, "Deleting", p, false))
        return -EINTR;
    struct file_info info;
    err = file_lstat(p, &info);                /* a link goes, not what it names */
    if (err < 0) {
        report_failure(r, "find", p, err);
        return err;
    }
    if (info.type != FILE_TYPE_DIR) {
        err = file_delete(p);
        if (err < 0) {
            report_failure(r, "delete", p, err);
            return err;
        }
        r->files++;
        r->items++;
        return 0;
    }
    /* Not into another volume mounted inside it, nor a bind mount's
     * folder (audit 13; review r3, finding 5): refused before anything is
     * deleted. The walk never crosses a mount either (finding 6). */
    char mounted[FILE_PATH_MAX];
    int held = path_holds_mount(p, mounted);
    if (held != 0) {
        char line[REPORT_LINE_MAX];
        if (held > 0)
            snprintf(line, sizeof line, "%s holds a mounted volume (%s): unmount it first.",
                     p, mounted);
        else
            snprintf(line, sizeof line, "Couldn't tell what is mounted inside %s (%s).", p,
                     error_name(held));
        r->failures++;
        report_note(r, line);
        return held > 0 ? -EBUSY : held;
    }
    struct delete_state state = { r, ctx };
    struct tree_remove t = { .progress = delete_progress, .failure = delete_failure,
                             .arg = &state };
    err = tree_remove(p, &t);
    r->files += (unsigned)t.files;
    r->folders += (unsigned)t.folders;
    if (t.cancelled)
        r->cancelled = true;
    if (err == 0)
        r->items++;
    return err;
}

/* ------------------------------------------------------------ moving -- */

int move_tree(const char *from, const char *to, struct op_report *r, struct op_context *ctx)
{
    char a[FILE_PATH_MAX], b[FILE_PATH_MAX];
    if (canonical(from, a, r, "move") < 0 || canonical(to, b, r, "move to") < 0)
        return -EINVAL;
    if (path_is_root(a) || path_is_top_level(a)) {
        char line[REPORT_LINE_MAX];
        snprintf(line, sizeof line, "%s is a volume: it can't be moved.", a);
        r->failures++;
        report_note(r, line);
        return -EBUSY;
    }
    if (path_is_within(b, a)) {
        char line[REPORT_LINE_MAX];
        snprintf(line, sizeof line, "Couldn't move %s into itself.", a);
        r->failures++;
        report_note(r, line);
        return -EINVAL;
    }
    progress(ctx, r, "Moving", a, true);
    struct file_info info;
    int err = file_lstat(a, &info);
    if (err < 0) {
        report_failure(r, "find", a, err);
        return err;
    }
    /* The same volume: one rename moves the whole tree, instantly. */
    err = file_rename(a, b);
    if (err == 0) {
        if (info.type == FILE_TYPE_DIR)
            r->folders++;
        else {
            r->files++;
            r->bytes += info.size;
        }
        r->items++;
        return 0;
    }
    if (err != -EXDEV) {
        report_failure(r, "move", a, err);
        return err;
    }

    /* Another volume: copy everything, then delete the original - but
     * only if the copy is complete. */
    unsigned failures_before = r->failures;
    bool made = false;
    err = copy_level(a, b, r, ctx, 0, COPY_SYNC | (keeps_modes(a) ? 0 : COPY_DEFAULT_MODES),
                     &made);
    if (err < 0 || r->failures != failures_before || r->cancelled) {
        /* The original stays whole, so the part-copy goes (audit 16, r3
         * L11): left behind, it looked like the moved thing (and in the
         * Trash, a note made it an item to restore, incomplete). Only what
         * this move made - a thing someone else put at `b` is never
         * touched. Its own failures are said, but don't change the answer:
         * the original is kept either way. */
        if (made) {
            struct op_report cleanup;
            report_init(&cleanup);
            if (delete_tree(b, &cleanup, NULL) < 0) {
                char line[REPORT_LINE_MAX];
                snprintf(line, sizeof line, "The incomplete copy %s couldn't be removed.",
                         b);
                report_note(r, line);
            }
        }
        char line[REPORT_LINE_MAX];
        snprintf(line, sizeof line, "%s was kept: it wasn't completely copied.", a);
        report_note(r, line);
        return err < 0 ? err : -EIO;
    }
    /* The delete's counts are not the user's "done" (the copy's are);
     * only its failures matter. */
    struct op_report removal;
    report_init(&removal);
    err = delete_tree(a, &removal, ctx);      /* never across a mount */
    if (err < 0) {
        r->failures += removal.failures;
        for (int i = 0; i < REPORT_LINES; i++)
            if (removal.lines[i][0] != '\0')
                report_note(r, removal.lines[i]);
        char line[REPORT_LINE_MAX];
        snprintf(line, sizeof line, "Everything was copied to %s, but the original "
                 "couldn't be removed completely.", b);
        report_note(r, line);
        if (removal.cancelled)
            r->cancelled = true;
        return err;
    }
    r->items++;
    return 0;
}

/* ------------------------------------------------------------ checks -- */

/* Fill `out` with the volume part of a canonical path ("/disk/a" ->
 * "/disk"). */
static void volume_of(const char *path, char *out, size_t size)
{
    size_t n = 1;
    while (path[n] != '\0' && path[n] != '/')
        n++;
    if (n >= size)
        n = size - 1;
    memcpy(out, path, n);
    out[n] = '\0';
}

const char *folder_write_problem(const char *dir)
{
    static char text[FILE_PATH_MAX + 96];
    if (path_is_root(dir))
        return "The top level (/) holds only the volumes. Open one of them, like /tmp "
               "or /disk, to put files there.";
    struct fs_info fs;
    int err = fs_info(dir, &fs);
    if (err < 0) {
        snprintf(text, sizeof text, "%s can't be reached: %s.", dir, error_name(err));
        return text;
    }
    if (fs.read_only) {
        char volume[FILE_PATH_MAX];
        volume_of(dir, volume, sizeof volume);
        snprintf(text, sizeof text, "%s is read-only: nothing in it can be created, "
                 "changed or deleted.", volume);
        return text;
    }
    return NULL;
}

const char *paste_problem(const char *source, const char *dir, bool cut, char *buffer,
                          size_t size)
{
    struct file_info info;
    int err = file_lstat(source, &info);
    if (err < 0) {
        snprintf(buffer, size, "%s can't be pasted: %s.", source, error_name(err));
        return buffer;
    }
    const char *problem = folder_write_problem(dir);
    if (problem != NULL) {
        strlcpy(buffer, problem, size);
        return buffer;
    }
    if (info.type == FILE_TYPE_DIR && path_is_within(dir, source)) {
        snprintf(buffer, size, "The folder %s can't be pasted into itself.", source);
        return buffer;
    }
    if (cut) {
        if (path_is_root(source) || path_is_top_level(source)) {
            snprintf(buffer, size, "%s is a volume: it can't be moved.", source);
            return buffer;
        }
        char parent[FILE_PATH_MAX];
        path_parent(source, parent);
        if (strcmp(parent, dir) == 0) {
            snprintf(buffer, size, "%s is already in this folder.", path_name(source));
            return buffer;
        }
        struct fs_info fs;
        if (fs_info(parent, &fs) == 0 && fs.read_only) {
            snprintf(buffer, size, "%s is on a read-only volume: it can be copied, but "
                     "not moved.", source);
            return buffer;
        }
    }
    return NULL;
}

