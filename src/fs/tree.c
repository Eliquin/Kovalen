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
 * deleted. Then the folder is read again from its start, until a pass
 * finds it empty.
 *
 * WHY FROM THE START EACH TIME. A listing that continued while names in
 * it are deleted works on FAT and ext4 (a deleted entry stays where it
 * was, or joins the one before) but not on every file system: the RAM
 * file system's position counts entries, and those after a deleted one
 * move up - half the names would be skipped. Reading from the start is
 * right on all of them; with TREE_BATCH names per pass the passes are n /
 * 64, and what they read again (FAT's deleted entries at the start) is
 * 1/64 of what the one-name-per-pass loop before read.
 *
 * MEMORY. Each level holds its batch of names (TREE_NAMES_BYTES, packed)
 * while the levels below it are deleted: at most TREE_DEPTH_MAX + 1
 * batches. The path below the top is one buffer, extended for a child and
 * cut back after it; one struct file_entry serves every listing (each is
 * closed before the level below starts).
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
    for (;;) {
        struct vfs_file *dir;
        err = vfs_open_beneath(w->base, length > 0 ? w->rel : ".",
                               FILE_READ | FILE_DIRECTORY | FILE_NOFOLLOW, &dir);
        if (err < 0)
            break;
        __atomic_add_fetch(&passes_done, 1, __ATOMIC_RELAXED);
        size_t count = 0, used = 0;
        uint64_t total = 0;
        for (;;) {
            int r = vfs_readdir(dir, &w->entry);
            if (r <= 0) {
                err = r;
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
        vfs_close(dir);
        if (err < 0)
            break;
        if (first) {
            held = total;
            first = false;
        }
        if (count == 0)
            break;                      /* empty */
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
        err = vfs_open(path, FILE_READ | FILE_DIRECTORY | FILE_NOFOLLOW, &w->base);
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
