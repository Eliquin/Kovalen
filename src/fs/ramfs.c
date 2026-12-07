/*
 * ramfs.c - a filesystem that lives entirely in RAM.
 *
 * Used for "/" (which only holds the mount points) and "/tmp" (scratch
 * space for programs). Everything is gone after a reboot.
 *
 * Each file or directory is a ram_node in a tree. A file's contents are
 * kept in whole pages of RAM: page n holds bytes n*4096 .. n*4096+4095.
 * A page is only allocated when written to; a "hole" (never written) reads
 * as zeros. The page array grows as the file does.
 *
 * Memory is RAM, so the filesystem is "full" when RAM runs low: it never
 * takes the last few MiB, which the kernel needs to keep running.
 *
 * Every node has an owner, a group and a mode, like on any Unix
 * filesystem: a new one belongs to whoever created it (cred_current()),
 * with mode 0644 (files) or 0755 (directories); chmod and chown change
 * them. The VFS does the checking (vfs.c); here they are only kept.
 */
#include "fs/vfs.h"
#include "proc/cred.h"
#include "mm/pmm.h"
#include "mm/kheap.h"
#include "mm/memory.h"
#include "lib/time.h"
#include "lib/string.h"
#include "lib/errno.h"
#include "lib/panic.h"

#define RESERVE_PAGES  1024          /* never use the last 4 MiB of RAM */
#define MAX_FILE_SIZE  (1ull << 32)  /* like FAT32: up to 4 GiB        */

struct ram_node {
    char              name[FILE_NAME_MAX];
    uint32_t          type;
    struct ram_node  *parent;
    struct list_node  children;          /* directories                 */
    struct list_node  sibling;           /* in parent->children         */
    phys_addr_t      *pages;             /* files: page array           */
    size_t            page_slots;
    uint64_t          size;
    int64_t           created, modified;
    uint32_t          open_count;
    /* Permissions (abi/file.h): kept exactly, as Unix filesystems do. */
    uint32_t          mode;
    uint32_t          uid, gid;
};

struct ramfs {
    struct ram_node *root;
    uint64_t         pages_used;
    /* Private folders (ramfs_make_private): the root's entries are seen
     * only by their owner and root - /home without a disk. */
    bool             private_root;
};

/* Is the root's entry `c` hidden from the calling thread? */
static bool hidden(const struct ramfs *r, const struct ram_node *dir, const struct ram_node *c)
{
    if (!r->private_root || dir != r->root)
        return false;
    struct cred me = cred_current();
    return !cred_is_root(&me) && me.uid != c->uid;
}

static int64_t now(void)
{
    int64_t t;
    return time_now(&t) ? t : 0;
}

static struct ram_node *new_node(const char *name, uint32_t type, struct ram_node *parent)
{
    struct ram_node *n = kzalloc(sizeof *n);
    if (n == NULL)
        return NULL;
    strlcpy(n->name, name, sizeof n->name);
    n->type = type;
    n->parent = parent;
    list_init(&n->children);
    list_node_init(&n->sibling);
    n->created = n->modified = now();
    struct cred c = cred_current();
    n->uid = c.uid;
    n->gid = c.gid;
    n->mode = type == FILE_TYPE_DIR ? 0755u : 0644u;
    if (parent != NULL) {
        list_push_back(&parent->children, &n->sibling);
        parent->modified = n->modified;
    }
    return n;
}

static void free_pages_from(struct ramfs *r, struct ram_node *n, size_t first_page)
{
    for (size_t i = first_page; i < n->page_slots; i++) {
        if (n->pages[i] != PHYS_NULL) {
            pmm_free_page(n->pages[i]);
            n->pages[i] = PHYS_NULL;
            r->pages_used--;
        }
    }
}

static void free_node(struct ramfs *r, struct ram_node *n)
{
    free_pages_from(r, n, 0);
    kfree(n->pages);
    if (list_node_linked(&n->sibling))
        list_remove(&n->sibling);
    kfree(n);
}

static struct ram_node *child(struct ram_node *dir, const char *name, size_t length)
{
    list_for_each(node, &dir->children) {
        struct ram_node *c = list_entry(node, struct ram_node, sibling);
        if (strlen(c->name) == length && strncmp(c->name, name, length) == 0)
            return c;
    }
    return NULL;
}

/*
 * Walk a relative path. Returns the node, or NULL with *error. With
 * `parent_out`, the last component is not looked up: *parent_out gets its
 * directory and *name_out points to it in `path`.
 */
static struct ram_node *walk(struct ramfs *r, const char *path, struct ram_node **parent_out,
                             const char **name_out, int *error)
{
    struct ram_node *n = r->root;
    const char *p = path;
    while (*p) {
        const char *end = p;
        while (*end && *end != '/')
            end++;
        if (n->type != FILE_TYPE_DIR) {
            *error = -ENOTDIR;
            return NULL;
        }
        if (*end == '\0' && parent_out != NULL) {
            *parent_out = n;
            *name_out = p;
            return n;
        }
        struct ram_node *c = child(n, p, (size_t)(end - p));
        if (c == NULL || hidden(r, n, c)) {
            *error = -ENOENT;
            return NULL;
        }
        n = c;
        p = *end ? end + 1 : end;
    }
    if (parent_out != NULL) {               /* the root has no parent */
        *error = -EBUSY;
        return NULL;
    }
    return n;
}

static struct ramfs *ramfs_of(struct filesystem *fs) { return fs->data; }

/* ------------------------------------------------------------ open files -- */

static int ramfs_open(struct filesystem *fs, const char *path, unsigned flags,
                      struct vfs_file *file)
{
    struct ramfs *r = ramfs_of(fs);
    int err = 0;
    struct ram_node *n = walk(r, path, NULL, NULL, &err);
    if (n == NULL && err == -ENOENT && (flags & FILE_CREATE)) {
        struct ram_node *parent;
        const char *name;
        if (walk(r, path, &parent, &name, &err) == NULL)
            return err;
        if (strlen(name) >= FILE_NAME_MAX)
            return -ENAMETOOLONG;
        /* "Not found" may only mean "hidden from you" (a private root):
         * creating it again would put two entries of one name side by
         * side. Refused like any other place that isn't yours. */
        if (child(parent, name, strlen(name)) != NULL)
            return -EACCES;
        n = new_node(name, FILE_TYPE_FILE, parent);
        if (n == NULL)
            return -ENOMEM;
    } else if (n == NULL) {
        return err;
    } else if ((flags & FILE_EXCLUSIVE) && (flags & FILE_CREATE)) {
        return -EEXIST;
    }
    if ((flags & FILE_TRUNCATE) && n->type == FILE_TYPE_FILE) {
        file->node = n;
        file->type = n->type;
        int busy = vfs_take_write_access(file);
        if (busy < 0)
            return busy;
        free_pages_from(r, n, 0);
        n->size = 0;
        n->modified = now();
    }
    n->open_count++;
    file->node = n;
    file->type = n->type;
    return 0;
}

static void ramfs_close(struct vfs_file *file)
{
    struct ram_node *n = file->node;
    KASSERT(n->open_count > 0);
    n->open_count--;
}

static long ramfs_read(struct vfs_file *file, uint64_t offset, void *buffer, size_t size)
{
    struct ram_node *n = file->node;
    if (offset >= n->size)
        return 0;
    if (size > n->size - offset)
        size = (size_t)(n->size - offset);
    uint8_t *out = buffer;
    size_t done = 0;
    while (done < size) {
        uint64_t position = offset + done;
        size_t page = (size_t)(position / PAGE_SIZE), in_page = position % PAGE_SIZE;
        size_t chunk = PAGE_SIZE - in_page;
        if (chunk > size - done)
            chunk = size - done;
        if (page < n->page_slots && n->pages[page] != PHYS_NULL)
            memcpy(out + done, (uint8_t *)phys_to_virt(n->pages[page]) + in_page, chunk);
        else
            memset(out + done, 0, chunk);           /* a hole */
        done += chunk;
    }
    return (long)done;
}

static bool can_take_page(void)
{
    struct pmm_stats stats;
    pmm_get_stats(&stats);
    return stats.free_pages > RESERVE_PAGES;
}

static long ramfs_write(struct vfs_file *file, uint64_t offset, const void *buffer,
                        size_t size)
{
    struct ramfs *r = ramfs_of(file->fs);
    struct ram_node *n = file->node;
    if (offset >= MAX_FILE_SIZE)
        return -EFBIG;
    if (size > MAX_FILE_SIZE - offset)
        size = (size_t)(MAX_FILE_SIZE - offset);

    /* Make the page array big enough. */
    size_t pages_needed = (size_t)((offset + size + PAGE_SIZE - 1) / PAGE_SIZE);
    if (pages_needed > n->page_slots) {
        size_t slots = n->page_slots ? n->page_slots : 4;
        while (slots < pages_needed)
            slots *= 2;
        phys_addr_t *grown = krealloc(n->pages, slots * sizeof *grown);
        if (grown == NULL)
            return -ENOSPC;
        memset(grown + n->page_slots, 0, (slots - n->page_slots) * sizeof *grown);
        n->pages = grown;
        n->page_slots = slots;
    }

    const uint8_t *in = buffer;
    size_t done = 0;
    while (done < size) {
        uint64_t position = offset + done;
        size_t page = (size_t)(position / PAGE_SIZE), in_page = position % PAGE_SIZE;
        size_t chunk = PAGE_SIZE - in_page;
        if (chunk > size - done)
            chunk = size - done;
        if (n->pages[page] == PHYS_NULL) {
            phys_addr_t fresh = can_take_page() ? pmm_alloc_page_zeroed() : PHYS_NULL;
            if (fresh == PHYS_NULL)
                break;                              /* RAM is "full" */
            n->pages[page] = fresh;
            r->pages_used++;
        }
        memcpy((uint8_t *)phys_to_virt(n->pages[page]) + in_page, in + done, chunk);
        done += chunk;
    }
    if (done == 0)
        return -ENOSPC;
    if (offset + done > n->size)
        n->size = offset + done;
    n->modified = now();
    return (long)done;
}

static int ramfs_truncate(struct vfs_file *file, uint64_t size)
{
    struct ramfs *r = ramfs_of(file->fs);
    struct ram_node *n = file->node;
    if (size > MAX_FILE_SIZE)
        return -EFBIG;
    if (size < n->size) {
        size_t keep = (size_t)((size + PAGE_SIZE - 1) / PAGE_SIZE);
        free_pages_from(r, n, keep);
        /* Zero the rest of the last kept page: growing again must show
         * zeros, not the old data. */
        if (size % PAGE_SIZE && keep > 0 && keep - 1 < n->page_slots &&
            n->pages[keep - 1] != PHYS_NULL)
            memset((uint8_t *)phys_to_virt(n->pages[keep - 1]) + size % PAGE_SIZE, 0,
                   PAGE_SIZE - size % PAGE_SIZE);
    }
    n->size = size;                 /* growing just makes a hole */
    n->modified = now();
    return 0;
}

static void fill_info(const struct ram_node *n, struct file_info *out)
{
    out->type = n->type;
    out->attributes = 0;
    out->size = n->type == FILE_TYPE_FILE ? n->size : 0;
    out->modified = n->modified;
    out->created = n->created;
    out->mode = n->mode;
    out->uid = n->uid;
    out->gid = n->gid;
    out->reserved = 0;
}

static int ramfs_readdir(struct vfs_file *file, uint64_t *cookie, struct file_entry *out)
{
    struct ram_node *dir = file->node;
    uint64_t index = 0;
    list_for_each(node, &dir->children) {
        if (index++ < *cookie)
            continue;
        struct ram_node *c = list_entry(node, struct ram_node, sibling);
        (*cookie)++;
        if (hidden(ramfs_of(file->fs), dir, c))
            continue;
        strlcpy(out->name, c->name, sizeof out->name);
        struct file_info info;
        fill_info(c, &info);
        out->type = info.type;
        out->attributes = 0;
        out->size = info.size;
        out->modified = info.modified;
        out->mode = info.mode;
        out->uid = info.uid;
        out->gid = info.gid;
        out->reserved = 0;
        return 1;
    }
    return 0;
}

static int ramfs_fstat(struct vfs_file *file, struct file_info *out)
{
    fill_info(file->node, out);
    return 0;
}

/* ----------------------------------------------------------------- names -- */

static int ramfs_stat(struct filesystem *fs, const char *path, struct file_info *out)
{
    int err;
    struct ram_node *n = walk(ramfs_of(fs), path, NULL, NULL, &err);
    if (n == NULL)
        return err;
    fill_info(n, out);
    return 0;
}

static int ramfs_mkdir(struct filesystem *fs, const char *path)
{
    struct ram_node *parent;
    const char *name;
    int err;
    if (walk(ramfs_of(fs), path, &parent, &name, &err) == NULL)
        return err;
    if (child(parent, name, strlen(name)) != NULL)
        return -EEXIST;
    return new_node(name, FILE_TYPE_DIR, parent) ? 0 : -ENOMEM;
}

static int remove_node(struct filesystem *fs, const char *path, uint32_t type)
{
    int err;
    struct ram_node *n = walk(ramfs_of(fs), path, NULL, NULL, &err);
    if (n == NULL)
        return err;
    if (n->type != type)
        return type == FILE_TYPE_DIR ? -ENOTDIR : -EISDIR;
    if (n->open_count > 0)
        return -EBUSY;
    if (type == FILE_TYPE_DIR && !list_empty(&n->children))
        return -ENOTEMPTY;
    n->parent->modified = now();
    free_node(ramfs_of(fs), n);
    return 0;
}

static int ramfs_unlink(struct filesystem *fs, const char *path)
{
    return remove_node(fs, path, FILE_TYPE_FILE);
}

static int ramfs_rmdir(struct filesystem *fs, const char *path)
{
    return remove_node(fs, path, FILE_TYPE_DIR);
}

static int ramfs_rename(struct filesystem *fs, const char *from, const char *to)
{
    struct ramfs *r = ramfs_of(fs);
    int err;
    struct ram_node *n = walk(r, from, NULL, NULL, &err);
    if (n == NULL)
        return err;
    if (n->open_count > 0)
        return -EBUSY;
    struct ram_node *parent;
    const char *name;
    if (walk(r, to, &parent, &name, &err) == NULL)
        return err;
    if (child(parent, name, strlen(name)) != NULL)
        return -EEXIST;
    list_remove(&n->sibling);
    n->parent->modified = now();
    strlcpy(n->name, name, sizeof n->name);
    n->parent = parent;
    list_push_back(&parent->children, &n->sibling);
    parent->modified = now();
    return 0;
}

static int ramfs_sync(struct filesystem *fs)
{
    (void)fs;
    return 0;                       /* nothing to write anywhere */
}

static int ramfs_statfs(struct filesystem *fs, struct fs_info *out)
{
    struct pmm_stats stats;
    pmm_get_stats(&stats);
    uint64_t available = stats.free_pages > RESERVE_PAGES ? stats.free_pages - RESERVE_PAGES : 0;
    memset(out, 0, sizeof *out);
    strlcpy(out->type, "ramfs", sizeof out->type);
    out->block_size = PAGE_SIZE;
    out->free_bytes = available * PAGE_SIZE;
    out->total_bytes = (available + ramfs_of(fs)->pages_used) * PAGE_SIZE;
    return 0;
}

static void destroy_tree(struct ramfs *r, struct ram_node *n)
{
    list_for_each_safe(node, &n->children)
        destroy_tree(r, list_entry(node, struct ram_node, sibling));
    free_node(r, n);
}

static void ramfs_unmount(struct filesystem *fs)
{
    struct ramfs *r = ramfs_of(fs);
    destroy_tree(r, r->root);
    kfree(r);
}

static int ramfs_chmod(struct filesystem *fs, const char *path, uint32_t mode)
{
    int err;
    struct ram_node *n = walk(ramfs_of(fs), path, NULL, NULL, &err);
    if (n == NULL)
        return err;
    n->mode = mode;
    return 0;
}

static int ramfs_chown(struct filesystem *fs, const char *path, uint32_t uid, uint32_t gid)
{
    int err;
    struct ram_node *n = walk(ramfs_of(fs), path, NULL, NULL, &err);
    if (n == NULL)
        return err;
    n->uid = uid;
    n->gid = gid;
    return 0;
}

static const struct fs_ops ramfs_ops = {
    .open = ramfs_open, .close = ramfs_close, .read = ramfs_read, .write = ramfs_write,
    .truncate = ramfs_truncate, .readdir = ramfs_readdir, .fstat = ramfs_fstat,
    .stat = ramfs_stat, .mkdir = ramfs_mkdir, .unlink = ramfs_unlink,
    .rmdir = ramfs_rmdir, .rename = ramfs_rename, .sync = ramfs_sync,
    .statfs = ramfs_statfs, .unmount = ramfs_unmount,
    .chmod = ramfs_chmod, .chown = ramfs_chown,
};

struct filesystem *ramfs_create(uint32_t uid, uint32_t gid, uint32_t mode)
{
    struct filesystem *fs = kzalloc(sizeof *fs);
    struct ramfs *r = kzalloc(sizeof *r);
    struct ram_node *root = new_node("", FILE_TYPE_DIR, NULL);
    if (fs == NULL || r == NULL || root == NULL) {
        kfree(fs);
        kfree(r);
        kfree(root);
        return NULL;
    }
    root->uid = uid;
    root->gid = gid;
    root->mode = mode & FILE_MODE_BITS;
    r->root = root;
    vfs_filesystem_init(fs, &ramfs_ops, "ramfs", r);
    return fs;
}

void ramfs_make_private(struct filesystem *fs)
{
    ramfs_of(fs)->private_root = true;
}
