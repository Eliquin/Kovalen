/*
 * walk.c - filling the index from the disks, a little at a time
 * (search.h).
 *
 * The walk keeps a stack of FOLDERS STILL TO READ (entry numbers, not
 * open folders): it opens one, reads all of it - adding its entries and
 * pushing its sub-folders - closes it, and takes the next. So only one
 * folder is ever open, however deep the tree, and the path of the folder
 * being read is built once, when it is opened; a sub-folder's path is
 * that plus its name, which is all the skip list needs.
 *
 * index_step() stops when its time budget is spent, so the walk can run
 * between the frames of a window (the self-test, --print) or, with no
 * real budget, on a thread of its own (worker.c). On a thread the window
 * may be showing this very index while it grows: the entries of each
 * batch are then added with ix->lock held, and the reading itself - the
 * system calls, nearly all the time - happens without it.
 *
 * A folder that can't be opened (another person's home, a disk that went
 * away) is counted and skipped. Hidden files and folders (a name starting
 * with '.', or the FAT "hidden" mark) are left out unless asked for, and
 * so is what they contain.
 */
#include "search.h"

#define BATCH 32

/* -------------------------------------------------------------- options -- */

/* Duplicates of places that are walked anyway (bind mounts: /config is
 * the person's ~/Settings, /home is /disk/Kovalen/Home or the vault's). */
static const char *const builtin_skip[] = {
    "/config", "/disk/Kovalen/Home", "/vault/Kovalen/Home",
};

/* "/a/b/" -> "/a/b"; false if it isn't a full path or doesn't fit. */
static bool clean_path(const char *path, char *out)
{
    size_t n = strlen(path);
    if (path[0] != '/' || n >= SEARCH_PLACE_MAX)
        return false;
    memcpy(out, path, n + 1);
    while (n > 1 && out[n - 1] == '/')
        out[--n] = '\0';
    return true;
}

bool index_options_add_root(struct index_options *o, const char *path)
{
    if (o->root_count >= SEARCH_PLACES_MAX)
        return false;
    if (!clean_path(path, o->roots[o->root_count]))
        return false;
    o->root_count++;
    return true;
}

bool index_options_add_skip(struct index_options *o, const char *path)
{
    if (o->skip_count >= SEARCH_SKIP_MAX)
        return false;
    if (!clean_path(path, o->skip[o->skip_count]))
        return false;
    o->skip_count++;
    return true;
}

void index_options_default(struct index_options *o)
{
    memset(o, 0, sizeof *o);
    for (size_t i = 0; i < sizeof builtin_skip / sizeof builtin_skip[0]; i++)
        index_options_add_skip(o, builtin_skip[i]);
    char own[SEARCH_PLACE_MAX];
    if (persist_folder(own, sizeof own))
        index_options_add_skip(o, own);         /* the index itself */
}

uint32_t index_options_hash(const struct index_options *o)
{
    uint32_t h = 2166136261u;
#define MIX(byte) (h = (h ^ (uint8_t)(byte)) * 16777619u)
    for (size_t i = 0; i < o->root_count; i++) {
        for (const char *p = o->roots[i]; *p; p++)
            MIX(*p);
        MIX(1);
    }
    MIX(2);
    for (size_t i = 0; i < o->skip_count; i++) {
        for (const char *p = o->skip[i]; *p; p++)
            MIX(*p);
        MIX(3);
    }
    MIX(o->hidden ? 4 : 5);
#undef MIX
    return h;
}

/* Is `path` one of the places left out? Spelled exactly (audit 17 L13):
 * names on ext4 are case sensitive, so "/Config" is not "/config"; a
 * place is added from the folder chooser, in the spelling the disk
 * gives, and the walk meets it in that same spelling (a FAT or exFAT
 * disk's names come back as they are stored). */
static bool skipped(const struct index *ix, const char *path)
{
    for (size_t i = 0; i < ix->options.skip_count; i++)
        if (strcmp(ix->options.skip[i], path) == 0)
            return true;
    return false;
}

/* Is `inner` inside `outer` (or the same)? Exactly, as skipped(). */
static bool inside(const char *inner, const char *outer)
{
    if (strcmp(outer, "/") == 0)
        return true;
    size_t n = strlen(outer);
    return strncmp(inner, outer, n) == 0 && (inner[n] == '\0' || inner[n] == '/');
}

/* ----------------------------------------------------------------- walk -- */

static void lock(struct index *ix)
{
    if (ix->lock != NULL)
        mutex_lock((mutex_t *)ix->lock);
}

static void unlock(struct index *ix)
{
    if (ix->lock != NULL)
        mutex_unlock((mutex_t *)ix->lock);
}

void walk_stop(struct index *ix)
{
    if (ix->handle >= 0)
        handle_close(ix->handle);
    ix->handle = -1;
    ix->pending_count = 0;
    ix->walking = false;
    ix->now[0] = '\0';
}

static bool push(struct index *ix, uint32_t entry, uint32_t depth)
{
    if (ix->pending_count == ix->pending_capacity) {
        size_t want = ix->pending_capacity ? ix->pending_capacity * 2 : 256;
        struct walk_folder *p = realloc(ix->pending, want * sizeof *p);
        if (p == NULL)
            return false;
        ix->pending = p;
        ix->pending_capacity = want;
    }
    ix->pending[ix->pending_count].entry = entry;
    ix->pending[ix->pending_count].depth = depth;
    ix->pending_count++;
    return true;
}

void index_begin(struct index *ix, const struct index_options *options)
{
    walk_stop(ix);
    lock(ix);
    index_free(ix);
    ix->options = *options;
    ix->walk_started = uptime_ms();
    uint32_t top = index_add(ix, "", SEARCH_NO_PARENT, 0, 0, true);
    unlock(ix);
    if (top == SEARCH_NO_PARENT)
        return;
    if (ix->options.root_count == 0)
        index_options_add_root(&ix->options, "/");
    for (size_t i = 0; i < ix->options.root_count; i++) {
        const char *root = ix->options.roots[i];
        bool covered = false;
        for (size_t j = 0; j < ix->options.root_count && !covered; j++)
            if (j != i && inside(root, ix->options.roots[j]) &&
                (!inside(ix->options.roots[j], root) || j < i))
                covered = true;                 /* inside another one (or twice) */
        if (covered || skipped(ix, root))
            continue;
        struct file_info info;
        if (file_stat(root, &info) < 0 || info.type != FILE_TYPE_DIR) {
            ix->unreadable++;
            continue;
        }
        uint32_t r = top;
        if (strcmp(root, "/") != 0) {
            /* A root other than "/" is named by its whole path minus the
             * leading '/' (index_path puts it back), with no parent: it is
             * not a result itself, only its contents. */
            lock(ix);
            r = index_add(ix, root + 1, SEARCH_NO_PARENT, 0, 0, true);
            unlock(ix);
            if (r == SEARCH_NO_PARENT)
                return;
        }
        if (!push(ix, r, 0))
            return;
    }
    ix->walking = ix->pending_count > 0;
    if (!ix->walking)
        ix->walk_ms = 0;
}

void index_start(struct index *ix, const char *root)
{
    struct index_options o = ix->options;
    o.root_count = 0;
    index_options_add_root(&o, root);
    index_begin(ix, &o);
}

/* Open the next folder on the stack; false when there is none. */
static bool open_next(struct index *ix)
{
    while (ix->pending_count > 0) {
        struct walk_folder f = ix->pending[--ix->pending_count];
        char path[SEARCH_PATH_MAX];
        if (!index_path(ix, f.entry, path, sizeof path))
            continue;
        int h = file_open(path, FILE_READ | FILE_DIRECTORY);
        if (h < 0) {
            ix->unreadable++;
            continue;
        }
        ix->handle = h;
        ix->reading = f.entry;
        ix->reading_depth = f.depth;
        lock(ix);                               /* the window shows `now` */
        strlcpy(ix->now, path, sizeof ix->now);
        ix->path_length = strlen(ix->now);
        unlock(ix);
        return true;
    }
    return false;
}

static bool hidden(const struct file_entry *fe)
{
    return fe->name[0] == '.' || (fe->attributes & FILE_ATTR_HIDDEN) != 0;
}

bool index_step(struct index *ix, uint32_t budget_ms)
{
    if (!ix->walking)
        return false;
    uint64_t start = uptime_ms();
    struct file_entry batch[BATCH];         /* about 9 KB of stack */
    bool out_of_memory = false;
    for (;;) {
        if (ix->cancel != NULL && __atomic_load_n(ix->cancel, __ATOMIC_RELAXED)) {
            walk_stop(ix);
            return false;
        }
        if (ix->handle < 0 && !open_next(ix))
            break;
        int n = 0;
        bool end = false;
        while (n < BATCH) {
            int r = dir_read(ix->handle, &batch[n]);
            if (r <= 0) {
                end = true;
                break;
            }
            n++;
        }
        lock(ix);
        for (int k = 0; k < n && !out_of_memory; k++) {
            struct file_entry *fe = &batch[k];
            fe->name[sizeof fe->name - 1] = '\0';
            if (fe->name[0] == '\0' || strcmp(fe->name, ".") == 0 || strcmp(fe->name, "..") == 0)
                continue;
            if (!ix->options.hidden && hidden(fe))
                continue;
            bool is_dir = fe->type == FILE_TYPE_DIR;
            /* A folder's path is the folder's and its name. One left out
             * is not in the index at all, nor anything in it. */
            char path[SEARCH_PATH_MAX];
            bool fits = false;
            if (is_dir) {
                size_t len = strlen(fe->name);
                fits = ix->path_length + 1 + len < sizeof ix->now;
                if (fits) {
                    memcpy(path, ix->now, ix->path_length);
                    size_t at = ix->path_length;
                    if (at != 1)
                        path[at++] = '/';       /* "/" + name: no second '/' */
                    memcpy(path + at, fe->name, len + 1);
                    if (skipped(ix, path))
                        continue;
                }
            }
            uint32_t e = index_add(ix, fe->name, ix->reading, fe->size, fe->modified, is_dir);
            if (e == SEARCH_NO_PARENT) {
                out_of_memory = true;           /* keep what we have */
                break;
            }
            if (!is_dir || !fits || ix->reading_depth + 1 >= SEARCH_MAX_DEPTH)
                continue;
            if (!push(ix, e, ix->reading_depth + 1))
                out_of_memory = true;
        }
        unlock(ix);
        if (out_of_memory)
            break;
        if (end) {
            handle_close(ix->handle);
            ix->handle = -1;
        }
        if (uptime_ms() - start >= budget_ms)
            return true;
    }
    walk_stop(ix);
    ix->walk_ms = uptime_ms() - ix->walk_started;
    int64_t now = 0;
    unix_time(&now);
    ix->built_at = now;
    /* Alone (no window watching this index), the orders are made now; a
     * thread's walk leaves them to its owner (worker.c). */
    if (ix->lock == NULL)
        index_finish(ix);
    return false;
}
