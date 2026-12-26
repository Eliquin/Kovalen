/*
 * tree.c - deleting a whole tree in batches, never following a link. See
 * tree.h for why; this is how.
 *
 * ONE FOLDER (delete_contents)
 * The folder is opened (through the confined lookup below the tree's top
 * folder, its last part not followed) and read from its start. The first
 * pass reads the whole listing - counting what the folder holds now, the
 * bound for "keeps growing" - and keeps the first names, up to
 * TREE_BATCH or TREE_NAMES_BYTES of names; later passes stop reading once
 * their batch is full. The listing is closed, then each name is looked at
 * (vfs_stat_beneath without following: a link is a link), a folder
 * emptied the same way one level deeper and removed, anything else
 * deleted. Then the next batch is read (see below), until a pass from
 * the start finds the folder empty.
 *
 * WHERE EACH BATCH IS READ FROM (K521). On a file system whose listing
 * keeps its place while names it gave are removed (vfs_listing_keeps_
 * place: FAT and exFAT keep a removed entry as a free slot, ext4 joins it
 * to the one before), the listing stays open and the next batch is read
 * on from where the last one ended: one sweep reads the folder once.
 * Reading from the start each time, as before, read FAT's freed slots
 * again in every batch - n^2/128 entries for n names (5,000 names: the
 * listing 7.3 times as long as for 1,000, measured). On the others (the
 * RAM file system: its place counts entries, and those after a removed
 * one move up, so going on would skip names) each batch is read from the
 * start, which costs nothing there: the removed names are gone.
 * Either way a sweep that found something is followed by one from the
 * start, and only a sweep from the start that finds the folder empty
 * ends it - so a name the listing went past (added behind it meanwhile,
 * or skipped by a file system that moved it) is never left behind.
 *
 * MEMORY. Each level holds its batch of names (TREE_NAMES_BYTES, packed)
 * while the levels below it are deleted: at most TREE_DEPTH_MAX + 1
 * batches. The path below the top is one buffer, extended for a child and
 * cut back after it; one struct file_entry serves every listing (a
 * batch's names are copied out before the level below starts; the
 * listing itself may stay open meanwhile - at most TREE_DEPTH_MAX + 1).
 */
#include "fs/tree.h"
#include "fs/vfs.h"
#include "mm/kheap.h"
#include "lib/string.h"
#include "lib/errno.h"
#include "lib/klog.h"

#define TREE_NAMES_BYTES 4096u  /* a batch's names, packed with their '\0' */

struct tree_walk {
    struct vfs_file          *base;     /* the top folder, open          */
    const struct tree_delete *how;
    uint32_t                  max_depth;
    const char               *top;      /* its path, for the log         */
    struct file_entry         entry;    /* the listing's current one     */
    char                      rel[FILE_PATH_MAX];  /* below the top: "" or "a/b" */
};

static uint64_t passes_done, names_deleted;

void tree_delete_counts(uint64_t *passes, uint64_t *deleted)
{
    *passes = __atomic_load_n(&passes_done, __ATOMIC_RELAXED);
    *deleted = __atomic_load_n(&names_deleted, __ATOMIC_RELAXED);
}

/* A file, a link or anything else that is not a folder: for a regular
 * file the caller's look first (vault.c's overwrite), then deleted - even
 * when the look failed: a shred that could not write still removes the
 * name. Through the confined calls below the top, or the plain ones when
 * the whole tree is this one name (w->base NULL). */
static int file_gone(struct tree_walk *w, const struct file_info *info)
{
    int err = 0;
    if (info->type == FILE_TYPE_FILE && w->how->before_unlink != NULL) {
        struct vfs_file *f;
        err = w->base != NULL
            ? vfs_open_beneath(w->base, w->rel, FILE_WRITE | FILE_NOFOLLOW, &f)
            : vfs_open(w->top, FILE_WRITE | FILE_NOFOLLOW, &f);
        if (err == 0) {
            err = w->how->before_unlink(f, info, w->how->arg);
            vfs_close(f);
        }
    }
    int gone = w->base != NULL ? vfs_unlink_beneath(w->base, w->rel) : vfs_unlink(w->top);
    return err < 0 ? err : gone;
}

static int delete_contents(struct tree_walk *w, uint32_t depth);

/* The name at w->rel (below the top): whatever it is, gone. */
static int delete_one(struct tree_walk *w, uint32_t depth)
{
    struct file_info info;
    int err = vfs_stat_beneath(w->base, w->rel, false, &info);
    if (err < 0)
        return err;
    if (info.type != FILE_TYPE_DIR)
        return file_gone(w, &info);
    err = delete_contents(w, depth + 1);
    return err < 0 ? err : vfs_rmdir_beneath(w->base, w->rel);
}

/* Everything in the folder at w->rel ("" is the top), which is `depth`
 * levels below the top. The folder itself stays. */
static int delete_contents(struct tree_walk *w, uint32_t depth)
{
    if (depth > w->max_depth)
        return -ENAMETOOLONG;
    char *names = kmalloc(TREE_NAMES_BYTES);
    if (names == NULL)
        return -ENOMEM;
    size_t length = strlen(w->rel);
    uint64_t held = 0, handled = 0;
    bool first = true;
    int err = 0;
    struct vfs_file *dir = NULL;        /* the listing, open while it goes on */
    bool swept = false;                 /* names found since it was opened  */
    for (;;) {
        if (dir == NULL) {
            err = vfs_open_beneath(w->base, length > 0 ? w->rel : ".",
                                   FILE_READ | FILE_DIRECTORY | FILE_NOFOLLOW, &dir);
            if (err < 0) {
                dir = NULL;
                break;
            }
            swept = false;
        }
        __atomic_add_fetch(&passes_done, 1, __ATOMIC_RELAXED);
        size_t count = 0, used = 0;
        uint64_t total = 0;
        bool at_end = false;
        for (;;) {
            int r = vfs_readdir(dir, &w->entry);
            if (r <= 0) {
                err = r;
                at_end = true;
                break;
            }
            const char *name = w->entry.name;
            if (strcmp(name, ".") == 0 || strcmp(name, "..") == 0)
                continue;
            total++;
            size_t n = strnlen(name, FILE_NAME_MAX - 1) + 1;
            if (count < TREE_BATCH && used + n <= TREE_NAMES_BYTES) {
                memcpy(names + used, name, n - 1);
                names[used + n - 1] = '\0';
                used += n;
                count++;
            } else if (!first) {
                break;                  /* the batch is full: enough */
            }
        }
        if (err < 0)
            break;
        /* The first pass read the whole listing (to count it); a file
         * system that loses its place reads every batch from the start;
         * a listing at its end is over. Each reopens for the next batch. */
        if (first || at_end || !vfs_listing_keeps_place(dir)) {
            vfs_close(dir);
            dir = NULL;
        }
        if (first) {
            held = total;
            first = false;
        }
        if (count == 0) {
            if (!swept)
                break;                  /* empty, read from the start */
            continue;                   /* a sweep ended: once more from the start */
        }
        swept = true;
        const char *name = names;
        for (size_t i = 0; i < count; i++, name += strlen(name) + 1) {
            /* More handled than it ever held, twice over: something keeps
             * adding names (or one can't be removed and comes back). */
            if (handled >= 2 * held + TREE_BATCH) {
                klog_warn("Tree: %s%s%s keeps growing while it is deleted (%lu names "
                          "handled, %lu were there): stopped", w->top, length > 0 ? "/" : "",
                          w->rel, handled, held);
                err = -EBUSY;
                break;
            }
            size_t n = strlen(name);
            if (length + (length > 0) + n >= FILE_PATH_MAX) {
                err = -ENAMETOOLONG;
                break;
            }
            if (length > 0)
                w->rel[length] = '/';
            memcpy(w->rel + length + (length > 0), name, n + 1);
            err = delete_one(w, depth);
            w->rel[length] = '\0';
            handled++;
            if (err == -ENOENT)
                err = 0;                /* gone meanwhile: what was wanted */
            if (err < 0)
                break;
            __atomic_add_fetch(&names_deleted, 1, __ATOMIC_RELAXED);
        }
        if (err < 0)
            break;
    }
    if (dir != NULL)
        vfs_close(dir);
    kfree(names);
    return err;
}

int tree_delete(const char *path, const struct tree_delete *how)
{
    static const struct tree_delete defaults = { 0, NULL, NULL, false };
    if (how == NULL)
        how = &defaults;
    struct tree_walk *w = kmalloc(sizeof *w);
    if (w == NULL)
        return -ENOMEM;
    w->base = NULL;
    w->how = how;
    w->max_depth = how->max_depth != 0 ? how->max_depth : TREE_DEPTH_MAX;
    w->top = path;
    w->rel[0] = '\0';
    struct file_info info;
    int err = vfs_lstat(path, &info);
    if (err == 0 && info.type != FILE_TYPE_DIR) {
        err = file_gone(w, &info);      /* one file, or a link: itself */
    } else if (err == 0) {
        /* No link is ever followed below it: the tree is walked by the
         * names it listed, and a folder swapped for a link by someone
         * else fails instead of leading out (FILE_NO_LINKS). */
        err = vfs_open(path, FILE_READ | FILE_DIRECTORY | FILE_NOFOLLOW | FILE_NO_LINKS,
                       &w->base);
        if (err == 0) {
            err = delete_contents(w, 0);
            vfs_close(w->base);
        }
        if (err == 0 && !how->keep_top)
            err = vfs_rmdir(path);
    }
    kfree(w);
    return err;
}
