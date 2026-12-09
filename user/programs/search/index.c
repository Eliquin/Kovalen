/*
 * index.c - every file and folder, walked a little at a time (search.h).
 *
 * The walk is the Music app's library scan (music/library.c) without the
 * music: a stack of open folders, one directory entry read per step,
 * stopped after a time budget so the window keeps drawing. Folders are
 * read depth-first; a folder that can't be opened (another person's
 * home, a disk that went away) is counted and skipped.
 */
#include "search.h"

void index_init(struct index *ix)
{
    memset(ix, 0, sizeof *ix);
}

static void walk_stop(struct index *ix)
{
    while (ix->depth > 0)
        handle_close(ix->stack[--ix->depth].handle);
    ix->walking = false;
    ix->now[0] = '\0';
}

void index_free(struct index *ix)
{
    walk_stop(ix);
    free(ix->entries);
    free(ix->names);
    free(ix->by_name);
    const char *const *skip = ix->skip;
    size_t skip_count = ix->skip_count;
    index_init(ix);
    ix->skip = skip;
    ix->skip_count = skip_count;
}

const char *index_name(const struct index *ix, uint32_t i)
{
    return ix->names + ix->entries[i].name;
}

/* Add an entry; its number, or SEARCH_NO_PARENT if memory ran out. */
uint32_t index_add(struct index *ix, const char *name, uint32_t parent, uint64_t size,
                    int64_t modified, bool is_dir)
{
    size_t length = strlen(name) + 1;
    if (ix->count == ix->capacity) {
        size_t want = ix->capacity ? ix->capacity * 2 : 4096;
        struct entry *e = realloc(ix->entries, want * sizeof *e);
        if (e == NULL)
            return SEARCH_NO_PARENT;
        ix->entries = e;
        ix->capacity = want;
    }
    if (ix->names_used + length > ix->names_capacity) {
        size_t want = ix->names_capacity ? ix->names_capacity * 2 : 65536;
        while (want < ix->names_used + length)
            want *= 2;
        if (want > 0xFFFFFFF0u)
            return SEARCH_NO_PARENT;            /* offsets are 32 bits */
        char *n = realloc(ix->names, want);
        if (n == NULL)
            return SEARCH_NO_PARENT;
        ix->names = n;
        ix->names_capacity = want;
    }
    struct entry *e = &ix->entries[ix->count];
    memset(e, 0, sizeof *e);
    e->name = (uint32_t)ix->names_used;
    e->parent = parent;
    e->size = size;
    e->modified = modified;
    e->is_dir = is_dir;
    memcpy(ix->names + ix->names_used, name, length);
    ix->names_used += length;
    if (parent != SEARCH_NO_PARENT) {
        if (is_dir)
            ix->folders++;
        else
            ix->files++;
    }
    ix->version++;
    return (uint32_t)ix->count++;
}

bool index_path(const struct index *ix, uint32_t i, char *out, size_t size)
{
    /* Collect the chain of parents, then write it from the top. */
    uint32_t chain[SEARCH_MAX_DEPTH + 2];
    int n = 0;
    for (uint32_t at = i; at != SEARCH_NO_PARENT && n < (int)(sizeof chain / sizeof chain[0]);
         at = ix->entries[at].parent)
        chain[n++] = at;
    size_t used = 0;
    if (size == 0)
        return false;
    out[0] = '\0';
    for (int k = n - 1; k >= 0; k--) {
        const char *name = index_name(ix, chain[k]);
        if (name[0] == '\0')
            continue;                           /* the root's empty name */
        size_t len = strlen(name);
        if (used + 1 + len + 1 > size)
            return false;
        out[used++] = '/';
        memcpy(out + used, name, len);
        used += len;
        out[used] = '\0';
    }
    if (used == 0 && size >= 2) {
        out[0] = '/';
        out[1] = '\0';
    }
    return true;
}

bool index_folder(const struct index *ix, uint32_t i, char *out, size_t size)
{
    uint32_t parent = ix->entries[i].parent;
    if (parent == SEARCH_NO_PARENT) {
        strlcpy(out, "/", size);
        return true;
    }
    return index_path(ix, parent, out, size);
}

static bool skipped(const struct index *ix, const char *path)
{
    for (size_t i = 0; i < ix->skip_count; i++)
        if (strcmp(ix->skip[i], path) == 0)
            return true;
    return false;
}

static bool push(struct index *ix, uint32_t entry)
{
    if (ix->depth >= SEARCH_MAX_DEPTH)
        return false;
    char path[SEARCH_PATH_MAX];
    if (!index_path(ix, entry, path, sizeof path))
        return false;
    int handle = file_open(path, FILE_READ | FILE_DIRECTORY);
    if (handle < 0) {
        ix->unreadable++;
        return false;
    }
    ix->stack[ix->depth].handle = handle;
    ix->stack[ix->depth].entry = entry;
    ix->depth++;
    strlcpy(ix->now, path, sizeof ix->now);
    return true;
}

void index_start(struct index *ix, const char *root)
{
    index_free(ix);
    ix->walk_started = uptime_ms();
    uint32_t top = index_add(ix, "", SEARCH_NO_PARENT, 0, 0, true);
    if (top == SEARCH_NO_PARENT)
        return;
    /* A root other than "/" (the self-test's) is named by its whole path
     * minus the leading '/': index_path puts it back. */
    if (strcmp(root, "/") != 0) {
        /* No parent: it is not a result itself, only its contents. */
        uint32_t r = index_add(ix, root[0] == '/' ? root + 1 : root, SEARCH_NO_PARENT, 0, 0, true);
        if (r == SEARCH_NO_PARENT)
            return;
        top = r;
    }
    ix->walking = push(ix, top);
}

bool index_step(struct index *ix, uint32_t budget_ms)
{
    if (!ix->walking)
        return false;
    uint64_t start = uptime_ms();
    unsigned n = 0;
    while (ix->depth > 0) {
        /* Look at the clock every 64 entries: it is a system call. */
        if ((++n & 63) == 0 && uptime_ms() - start >= budget_ms)
            return true;
        struct walk_dir *d = &ix->stack[ix->depth - 1];
        struct file_entry fe;
        int r = dir_read(d->handle, &fe);
        if (r <= 0) {
            handle_close(d->handle);
            ix->depth--;
            continue;
        }
        fe.name[sizeof fe.name - 1] = '\0';
        if (strcmp(fe.name, ".") == 0 || strcmp(fe.name, "..") == 0 || fe.name[0] == '\0')
            continue;
        bool is_dir = fe.type == FILE_TYPE_DIR;
        uint32_t e = index_add(ix, fe.name, d->entry, is_dir ? 0 : fe.size, fe.modified, is_dir);
        if (e == SEARCH_NO_PARENT) {
            walk_stop(ix);                      /* out of memory: keep what we have */
            break;
        }
        if (is_dir) {
            char path[SEARCH_PATH_MAX];
            if (index_path(ix, e, path, sizeof path) && !skipped(ix, path))
                push(ix, e);
        }
    }
    walk_stop(ix);
    ix->walk_ms = uptime_ms() - ix->walk_started;
    index_finish(ix);
    return false;
}

void index_finish(struct index *ix)
{
    /* Everything in name order, once, for the searches to come. */
    free(ix->by_name);
    ix->by_name = malloc((ix->count + 1) * sizeof *ix->by_name);
    ix->by_name_count = 0;
    if (ix->by_name != NULL) {
        for (size_t i = 0; i < ix->count; i++)
            if (ix->entries[i].parent != SEARCH_NO_PARENT)
                ix->by_name[ix->by_name_count++] = (uint32_t)i;
        sort_entries(ix, ix->by_name, ix->by_name_count, COL_NAME, false);
    }
}
