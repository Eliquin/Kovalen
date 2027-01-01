/*
 * ramfs.c - a filesystem that lives entirely in RAM.
 *
 * Used for "/" (which only holds the mount points) and "/tmp" (scratch
 * space for programs). Everything is gone after a reboot.
 *
 * NAMES AND FILES. A ram_node is a NAME in a folder (its place in the
 * tree); a ram_inode is the FILE itself: its contents, size, times,
 * owner and mode. A file may have several names (hard links, vfs_link):
 * several ram_nodes pointing to one ram_inode, which counts them
 * (`links`). A folder and a symbolic link always have exactly one. An open
 * file holds the inode (struct vfs_file's node), so every name of a file
 * is the same file to the VFS: the same entry in the write-access table,
 * the same page cache, and "open, so it can't be deleted" (-EBUSY) through
 * any name. The inode is freed when its last name and its last open are
 * gone.
 *
 * A file's contents are kept in whole pages of RAM: page n holds bytes
 * n*4096 .. n*4096+4095. A page is only allocated when written to; a
 * "hole" (never written) reads as zeros. The page array grows as the file
 * does. A symbolic link keeps its target text instead (abi/file.h).
 *
 * LIMITS (G5). Memory is RAM, so the filesystem is "full" when RAM runs
 * low: it never takes the last RESERVE_PAGES (4 MiB), which the kernel
 * needs to keep running - not for a file's pages, not for its page array,
 * and not for a new name or inode either (their heap blocks come out of
 * the same RAM; can_take_pages checks before each). On top of that each
 * file system has limits of its own (struct ramfs_limits, vfs.h): pages
 * (0: only the RAM reserve), inodes and names per folder. Every limit
 * reached is -ENOSPC, and nothing is half done: a write stops at the last
 * whole page it got (a short write), a page array that can't grow leaves
 * the file as it was, a name or inode that can't be made leaves no trace.
 * ramfs_fail_allocations makes the n-th allocation fail, so the tests can
 * reach each of those paths on purpose.
 *
 * COUNTERS. None can wrap. `next_place` (64 bits) grows by one per name
 * added: 2^64 of them would take centuries at a billion a second
 * (attach() asserts it all the same). `count` (32 bits) is held under
 * limits.max_entries, `links` under MAX_LINKS, `open_count` is refused
 * (-EMFILE) one short of 2^32, `inodes` is held under limits.max_inodes
 * and `pages_used` can't pass the RAM there is.
 *
 * Every file has an owner, a group and a mode, like on any Unix
 * filesystem: a new one belongs to whoever created it (cred_current()),
 * with mode 0644 (files), 0755 (directories) or 0777 (links); chmod and
 * chown change them. The VFS does the checking (vfs.c); here they are
 * only kept. The VFS also does all link FOLLOWING: here a link is a leaf,
 * walking through it is -ENOTDIR and opening it -ELOOP.
 *
 * BIG FOLDERS (K143). A folder's names are a list, in the order they
 * were added, and each name has its PLACE: a number that only grows along
 * the list (the folder counts them out, `next_place`). A readdir cookie is
 * "the place after the last entry read", not an index, so removing an
 * entry never moves the others: nothing is skipped or read twice, a name
 * added while someone reads comes once at the end (a renamed one is a new
 * name, at the end). The folder remembers the entry read last (`cursor`;
 * when that entry goes, the one before it), so the next read starts right
 * there: reading a folder of n names takes O(n) steps, not O(n^2). Names
 * are found by a hash table once a folder has HASH_FROM of them (a small
 * folder - most of / and /tmp - keeps none and walks its short list); the
 * table doubles with the folder and shrinks with it.
 */
#include "fs/vfs.h"
#include "proc/cred.h"
#include "mm/pmm.h"
#include "mm/kheap.h"
#include "mm/memory.h"
#include "mm/reclaim.h"
#include "lib/time.h"
#include "lib/string.h"
#include "lib/errno.h"
#include "lib/panic.h"

#define RESERVE_PAGES  RAMFS_RESERVE_PAGES  /* never the last 4 MiB (vfs.h) */
/* Clean cache pages to give back at once when short, beyond the need:
 * a big write then doesn't come back for every page. */
#define RECLAIM_BATCH_PAGES 64
#define MAX_FILE_SIZE  (1ull << 32)  /* like FAT32: up to 4 GiB        */
#define MAX_LINKS      65000         /* names one file may have        */
#define MAX_FILE_PAGES (MAX_FILE_SIZE / PAGE_SIZE)
/* The default limits (struct ramfs_limits). A name and its inode cost
 * about 640 bytes of heap: a million of them, 640 MiB, is far more than
 * /tmp needs and still refuses a runaway program long before the RAM is
 * gone. A folder of a million names has a hash table of 8 MiB. */
#define DEFAULT_MAX_INODES  (1u << 20)
#define DEFAULT_MAX_ENTRIES (1u << 20)
#define HASH_FROM      16            /* a folder this big gets a table */
#define HASH_FIRST     32            /* its first size (buckets)       */

struct ram_node;

struct ram_inode {
    uint32_t          type;
    phys_addr_t      *pages;             /* files: page array           */
    size_t            page_slots;
    uint64_t          size;              /* files: bytes; links: target */
    char             *target;            /* links: the target text      */
    struct ram_node  *dir;               /* folders: their (one) name   */
    int64_t           created, modified;
    /* The rest of the times (SYS_FILE_TIMES, K236): reading never moves
     * `accessed` (abi/file.h, FILE TIMES); `changed` moves with every
     * change of the contents or the metadata. */
    int64_t           accessed, changed;
    uint32_t          accessed_ns, modified_ns, changed_ns, created_ns;
    uint32_t          open_count;
    uint32_t          links;             /* names (ram_nodes) it has    */
    /* Permissions (abi/file.h): kept exactly, as Unix filesystems do. */
    uint32_t          mode;
    uint32_t          uid, gid;
    /* struct vfs_stamp: a number never given to another inode, and the
     * last change (both from `sequence`, so they only grow). */
    uint64_t          identity, changes;
};

struct ram_node {
    char              name[FILE_NAME_MAX];
    struct ram_node  *parent;
    struct list_node  children;          /* folders                     */
    struct list_node  sibling;           /* in parent->children         */
    struct ram_inode *inode;
    uint64_t          place;             /* in parent: grows along the list */
    uint32_t          hash;              /* of the name (name_hash)     */
    struct ram_node  *hash_next;         /* in parent's table's bucket  */
    /* Folders: */
    struct ram_node **table;             /* names by hash, or NULL      */
    uint32_t          buckets;           /* table's size (a power of 2) */
    uint32_t          count;             /* names in `children`         */
    uint64_t          next_place;        /* for the next name added     */
    struct ram_node  *cursor;            /* the entry readdir read last */
};

struct ramfs {
    struct ram_node *root;
    uint64_t         pages_used;
    /* Private folders (ramfs_make_private): the root's entries are seen
     * only by their owner and root - /home without a disk. */
    bool             private_root;
    /* Names of open files can go (ramfs_unlink_open): Unix's rule, for
     * /dev/shm - the file lives on, nameless, until its last open (a
     * mapping holds one) is gone. Elsewhere an open file is busy. */
    bool             unlink_open;
    /* Work counted for the tests (ramfs_steps): entries readdir stepped
     * over, names a lookup compared. */
    uint64_t         readdir_steps, lookup_steps;
    /* LIMITS (above): what is allowed, and the inodes alive now (named,
     * or nameless and still open). */
    struct ramfs_limits limits;
    uint64_t         inodes;
    /* What each account holds here, for the per-account limits (audit 9,
     * K1012: one account could take /tmp's or /dev/shm's whole share of
     * the RAM, or every inode, from everybody else). Root is not counted.
     * A slot is free when it holds nothing. The table grows as more
     * accounts hold things at once (16, doubled, up to
     * RAMFS_ACCOUNT_SLOTS): a fixed table would refuse every account past
     * its size outright (fresh review of audit 9). */
    struct ram_account {
        uint32_t uid;
        uint32_t inodes;
        uint64_t pages;
    } *accounts;
    uint32_t account_slots;
    /* Fault injection for the tests (ramfs_fail_allocations): allocations
     * still allowed before one fails (-1: never fail). */
    int64_t          fail_after;
};

/* ------------------------------------------------- per-account limits -- */

static bool accounting(const struct ramfs *r)
{
    return r->limits.account_pages != 0 || r->limits.account_inodes != 0;
}

/* The slot of `uid` (with `make`, a free one taken for it); NULL for root,
 * with no per-account limits, or when every slot is taken by others. */
static struct ram_account *account_of(struct ramfs *r, uint32_t uid, bool make)
{
    if (uid == UID_ROOT || !accounting(r))
        return NULL;
    struct ram_account *free_slot = NULL;
    for (size_t i = 0; i < r->account_slots; i++) {
        struct ram_account *a = &r->accounts[i];
        bool empty = a->inodes == 0 && a->pages == 0;
        if (!empty && a->uid == uid)
            return a;
        if (empty && free_slot == NULL)
            free_slot = a;
    }
    if (make && free_slot == NULL && r->account_slots < RAMFS_ACCOUNT_SLOTS) {
        /* Every slot holds something: a table twice the size. The callers
         * hold the file system's mutex (they may sleep), never a spinlock. */
        uint32_t slots = r->account_slots ? r->account_slots * 2 : 16;
        if (slots > RAMFS_ACCOUNT_SLOTS)
            slots = RAMFS_ACCOUNT_SLOTS;
        struct ram_account *bigger = kzalloc(slots * sizeof *bigger);
        if (bigger != NULL) {
            if (r->account_slots != 0)
                memcpy(bigger, r->accounts, r->account_slots * sizeof *bigger);
            free_slot = &bigger[r->account_slots];
            kfree(r->accounts);
            r->accounts = bigger;
            r->account_slots = slots;
        }
    }
    if (make && free_slot != NULL)
        free_slot->uid = uid;
    return make ? free_slot : NULL;
}

/* May `uid` have one more inode / `pages` more data pages here? */
static bool account_may(struct ramfs *r, uint32_t uid, uint32_t inodes, uint64_t pages)
{
    if (uid == UID_ROOT || !accounting(r))
        return true;
    struct ram_account *a = account_of(r, uid, true);
    if (a == NULL)
        return false;                   /* no memory for its record, or the table's
                                         * most accounts hold things already */
    if (r->limits.account_inodes != 0 && a->inodes + inodes > r->limits.account_inodes)
        return false;
    if (r->limits.account_pages != 0 && a->pages + pages > r->limits.account_pages)
        return false;
    return true;
}

static void account_change(struct ramfs *r, uint32_t uid, int inodes, int64_t pages)
{
    struct ram_account *a = account_of(r, uid, inodes > 0 || pages > 0);
    if (a == NULL)
        return;
    a->inodes = inodes < 0 && a->inodes < (uint32_t)-inodes ? 0 : a->inodes + (uint32_t)inodes;
    a->pages = pages < 0 && a->pages < (uint64_t)-pages ? 0 : a->pages + (uint64_t)pages;
}

/* Should this allocation fail (ramfs_fail_allocations)? */
static bool injected_failure(struct ramfs *r)
{
    if (r->fail_after < 0)
        return false;
    if (r->fail_after == 0)
        return true;
    r->fail_after--;
    return false;
}

/* May the file system take `pages` more pages of RAM (for data, a page
 * array or the heap blocks of a name), keeping the kernel's reserve? */
static bool free_above_reserve(uint64_t pages)
{
    /* On every page a write takes: the lock-free count (audit MM-5). */
    uint64_t free_pages = pmm_free_pages_now();
    return free_pages > RESERVE_PAGES && free_pages - RESERVE_PAGES > pages;
}

/* Pages for a file or a record, above the reserve. Short of them, the
 * caches' clean pages are given back first (mm/reclaim.h; K654: before,
 * /tmp was "full" while the page and block caches held 45 MiB of clean
 * copies). Only TRYING their locks: this thread holds the file system's. */
static bool can_take_pages(uint64_t pages)
{
    for (int attempt = 0; attempt < 4; attempt++) {
        if (free_above_reserve(pages))
            return true;
        if (reclaim_clean_memory(pages + RECLAIM_BATCH_PAGES, RECLAIM_TRY) == 0)
            return false;
    }
    return free_above_reserve(pages);
}

/* A heap block for the file system's own records, under the reserve. */
static void *ram_alloc(struct ramfs *r, size_t size)
{
    if (injected_failure(r) || !can_take_pages(1))
        return NULL;
    return kzalloc(size);
}

/* Is the root's entry `c` hidden from the calling thread? */
static bool hidden(const struct ramfs *r, const struct ram_node *dir, const struct ram_node *c)
{
    if (!r->private_root || dir != r->root)
        return false;
    struct cred me = cred_current();
    return !cred_is_root(&me) && me.uid != c->inode->uid;
}

/* Numbers for struct vfs_stamp, shared by every RAM file system (each
 * has its own lock): an inode's identity, and the moment of each change. */
static uint64_t sequence;

static uint64_t next_in_sequence(void)
{
    return __atomic_add_fetch(&sequence, 1, __ATOMIC_RELAXED);
}

/* The inode changed: its bytes or size, its names or entries, its owner,
 * mode or link count. */
static void changed(struct ram_inode *inode)
{
    inode->changes = next_in_sequence();
}

static int64_t now(void)
{
    int64_t t;
    return time_now(&t) ? t : 0;
}

/* The contents (or a folder's names) changed: the modified and change
 * times move to now. */
static void stamp(struct ram_inode *inode)
{
    inode->modified = inode->changed = now();
    inode->modified_ns = inode->changed_ns = 0;
}

/* ------------------------------------------------------ a folder's names -- */

static uint32_t name_hash(const char *name, size_t length)
{
    uint32_t h = 2166136261u;               /* FNV-1a */
    for (size_t i = 0; i < length; i++) {
        h ^= (uint8_t)name[i];
        h *= 16777619u;
    }
    return h;
}

static struct ram_node *entry_of(struct list_node *node)
{
    return list_entry(node, struct ram_node, sibling);
}

static void table_put(struct ram_node *dir, struct ram_node *c)
{
    struct ram_node **bucket = &dir->table[c->hash & (dir->buckets - 1)];
    c->hash_next = *bucket;
    *bucket = c;
}

/* The table size for a folder of `count` names that has `buckets` now:
 * none below HASH_FROM (with some slack, so a folder at the edge doesn't
 * build and free it all the time), at most one name per bucket on
 * average, and half the size when three quarters of it are empty. */
static uint32_t table_size_for(uint32_t count, uint32_t buckets)
{
    if (buckets == 0)
        return count >= HASH_FROM ? HASH_FIRST : 0;
    if (count > buckets)
        return buckets * 2;
    if (count < HASH_FROM / 2)
        return 0;
    if (buckets > HASH_FIRST && count < buckets / 4)
        return buckets / 2;
    return buckets;
}

/* Make the folder's table `buckets` big (0: none) and put every name in
 * it. False if there was no memory: the old table stays as it was. */
static bool resize_table(struct ram_node *dir, uint32_t buckets)
{
    struct ram_node **table = NULL;
    if (buckets > 0) {
        table = kzalloc(buckets * sizeof *table);
        if (table == NULL)
            return false;           /* lookups still work, just slower */
    }
    kfree(dir->table);
    dir->table = table;
    dir->buckets = buckets;
    if (table != NULL)
        list_for_each(node, &dir->children)
            table_put(dir, entry_of(node));
    return true;
}

/* Put the name `c` into the folder `dir`, at the end. */
static void attach(struct ram_node *dir, struct ram_node *c)
{
    c->parent = dir;
    KASSERT(dir->next_place != UINT64_MAX);     /* (COUNTERS, above) */
    c->place = dir->next_place++;
    c->hash = name_hash(c->name, strlen(c->name));
    list_push_back(&dir->children, &c->sibling);
    dir->count++;
    uint32_t want = table_size_for(dir->count, dir->buckets);
    if ((want == dir->buckets || !resize_table(dir, want)) && dir->table != NULL)
        table_put(dir, c);
}

/* Take the name `c` out of its folder. A readdir cursor on it moves back
 * to the entry before it, which a reader has already read. */
static void detach(struct ram_node *c)
{
    struct ram_node *dir = c->parent;
    if (dir->cursor == c)
        dir->cursor = c->sibling.prev == &dir->children ? NULL : entry_of(c->sibling.prev);
    if (dir->table != NULL) {
        struct ram_node **link = &dir->table[c->hash & (dir->buckets - 1)];
        while (*link != c)
            link = &(*link)->hash_next;
        *link = c->hash_next;
    }
    c->hash_next = NULL;
    list_remove(&c->sibling);
    KASSERT(dir->count > 0);
    dir->count--;
    uint32_t want = table_size_for(dir->count, dir->buckets);
    if (want != dir->buckets)
        resize_table(dir, want);    /* the old one is still right if not */
}

/* A new name in `parent` (NULL: the root) for `inode`. NULL: no memory,
 * or the folder is full (limits.max_entries). */
static struct ram_node *new_name(struct ramfs *r, const char *name, struct ram_inode *inode,
                                 struct ram_node *parent)
{
    if (parent != NULL && parent->count >= r->limits.max_entries)
        return NULL;
    struct ram_node *n = ram_alloc(r, sizeof *n);
    if (n == NULL)
        return NULL;
    strlcpy(n->name, name, sizeof n->name);
    n->inode = inode;
    list_init(&n->children);
    list_node_init(&n->sibling);
    inode->links++;
    changed(inode);
    if (inode->type == FILE_TYPE_DIR)
        inode->dir = n;
    if (parent != NULL) {
        attach(parent, n);
        stamp(parent->inode);
        changed(parent->inode);
    }
    return n;
}

/* A new inode of `type`, owned by the caller, with no name yet (not
 * counted in r->inodes: the caller does that once it keeps it). NULL: no
 * memory or the inode limit reached. */
static struct ram_inode *new_inode(struct ramfs *r, uint32_t type)
{
    if (r->inodes >= r->limits.max_inodes)
        return NULL;
    struct cred me = cred_current();
    if (!account_may(r, me.uid, 1, 0))
        return NULL;
    struct ram_inode *inode = ram_alloc(r, sizeof *inode);
    if (inode == NULL)
        return NULL;
    inode->type = type;
    inode->identity = next_in_sequence();
    inode->created = inode->modified = inode->accessed = inode->changed = now();
    struct cred c = cred_current();
    inode->uid = c.uid;
    inode->gid = c.gid;
    inode->mode = type == FILE_TYPE_DIR ? 0755u : type == FILE_TYPE_LINK ? 0777u : 0644u;
    return inode;
}

/* A new file, folder or link, owned by the caller, under the name `name`.
 * NULL: no memory or a limit reached (the caller says -ENOSPC). */
static struct ram_node *new_node(struct ramfs *r, const char *name, uint32_t type,
                                 struct ram_node *parent)
{
    struct ram_inode *inode = new_inode(r, type);
    if (inode == NULL)
        return NULL;
    struct ram_node *n = new_name(r, name, inode, parent);
    if (n == NULL) {
        kfree(inode);
    } else {
        r->inodes++;
        account_change(r, inode->uid, 1, 0);
    }
    return n;
}

static void shrink_slots(struct ram_inode *n, size_t pages);

static void free_pages_from(struct ramfs *r, struct ram_inode *n, size_t first_page)
{
    for (size_t i = first_page; i < n->page_slots; i++) {
        if (n->pages[i] != PHYS_NULL) {
            pmm_free_page(n->pages[i]);
            n->pages[i] = PHYS_NULL;
            r->pages_used--;
            account_change(r, n->uid, 0, -1);
        }
    }
}

/* Free the inode if nothing holds it any more: no name, no open. */
static void inode_maybe_free(struct ramfs *r, struct ram_inode *inode)
{
    if (inode->links > 0 || inode->open_count > 0)
        return;
    free_pages_from(r, inode, 0);
    account_change(r, inode->uid, -1, 0);
    kfree(inode->pages);
    kfree(inode->target);
    kfree(inode);
    KASSERT(r->inodes > 0);
    r->inodes--;
}

/* Remove the name `n` (out of its folder) and free it; its inode goes
 * when that was its last name and nobody has it open. */
static void free_node(struct ramfs *r, struct ram_node *n)
{
    struct ram_inode *inode = n->inode;
    if (n->parent != NULL && list_node_linked(&n->sibling)) {
        detach(n);
        changed(n->parent->inode);
    }
    KASSERT(inode->links > 0);
    inode->links--;
    changed(inode);
    if (inode->dir == n)
        inode->dir = NULL;
    kfree(n->table);
    kfree(n);
    inode_maybe_free(r, inode);
}

static bool is_named(const struct ram_node *c, const char *name, size_t length)
{
    return strlen(c->name) == length && strncmp(c->name, name, length) == 0;
}

/* The name `name` (`length` bytes) in the folder `dir`, or NULL. */
static struct ram_node *child(struct ramfs *r, struct ram_node *dir, const char *name,
                              size_t length)
{
    if (dir->table != NULL) {
        uint32_t h = name_hash(name, length);
        for (struct ram_node *c = dir->table[h & (dir->buckets - 1)]; c; c = c->hash_next) {
            r->lookup_steps++;
            if (c->hash == h && is_named(c, name, length))
                return c;
        }
        return NULL;
    }
    list_for_each(node, &dir->children) {
        struct ram_node *c = entry_of(node);
        r->lookup_steps++;
        if (is_named(c, name, length))
            return c;
    }
    return NULL;
}

/*
 * Walk a relative path. Returns the node, or NULL with *error. With
 * `parent_out`, the last component is not looked up: *parent_out gets its
 * directory and *name_out points to it in `path`. A link on the way is
 * not a folder (-ENOTDIR): following it is the VFS's job.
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
        if (n->inode->type != FILE_TYPE_DIR) {
            *error = -ENOTDIR;
            return NULL;
        }
        if (*end == '\0' && parent_out != NULL) {
            *parent_out = n;
            *name_out = p;
            return n;
        }
        struct ram_node *c = child(r, n, p, (size_t)(end - p));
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

/*
 * The folder and the (new) name for creating `path`: -EEXIST if the name
 * is taken - or -EACCES if it is taken but hidden from the caller (a
 * private root): creating it again would put two entries of one name side
 * by side, and saying "exists" would tell what is hidden.
 */
static int place_for(struct ramfs *r, const char *path, struct ram_node **parent_out,
                     const char **name_out)
{
    int err;
    if (walk(r, path, parent_out, name_out, &err) == NULL)
        return err;
    if (strlen(*name_out) >= FILE_NAME_MAX)
        return -ENAMETOOLONG;
    struct ram_node *there = child(r, *parent_out, *name_out, strlen(*name_out));
    if (there != NULL)
        return hidden(r, *parent_out, there) ? -EACCES : -EEXIST;
    return 0;
}

/* ------------------------------------------------------------ open files -- */

static int ramfs_open(struct filesystem *fs, const char *path, unsigned flags,
                      struct vfs_file *file)
{
    struct ramfs *r = ramfs_of(fs);
    int err = 0;
    struct ram_node *n = walk(r, path, NULL, NULL, &err);
    if (flags & FILE_UNNAMED) {
        /* K246: a file with no name at all, in the folder `path` (the VFS
         * checked the rights). It is never in any folder, so nobody can
         * reach it but through this open (and what is passed on from
         * it); it lives while it is open (a mapping holds an open) and
         * goes with the last, as an unlinked open file here does. Only
         * where names of open files may go (vfs.h: unnamed_files). */
        KASSERT(r->unlink_open);
        if (n == NULL)
            return err;
        if (n->inode->type != FILE_TYPE_DIR)
            return -ENOTDIR;
        struct ram_inode *inode = new_inode(r, FILE_TYPE_FILE);
        if (inode == NULL)
            return -ENOSPC;
        inode->mode = 0600u;            /* (it has no name to share by) */
        r->inodes++;
        account_change(r, inode->uid, 1, 0);
        inode->open_count = 1;
        file->node = inode;
        file->type = FILE_TYPE_FILE;
        return 0;
    }
    if (n == NULL && err == -ENOENT && (flags & FILE_CREATE)) {
        struct ram_node *parent;
        const char *name;
        err = place_for(r, path, &parent, &name);
        if (err < 0)
            return err == -EEXIST ? -EACCES : err;   /* there: only hidden */
        n = new_node(r, name, FILE_TYPE_FILE, parent);
        if (n == NULL)
            return -ENOSPC;
    } else if (n == NULL) {
        return err;
    } else if ((flags & FILE_EXCLUSIVE) && (flags & FILE_CREATE)) {
        return -EEXIST;
    }
    struct ram_inode *inode = n->inode;
    if (inode->type == FILE_TYPE_LINK)
        return -ELOOP;                      /* the VFS follows links, not us */
    if (inode->open_count == UINT32_MAX)
        return -EMFILE;                     /* (COUNTERS, above) */
    /* (FILE_TRUNCATE never reaches a driver: the VFS empties the file
     * with ramfs_truncate after the open - vfs_open.) */
    inode->open_count++;
    file->node = inode;
    file->type = inode->type;
    return 0;
}

static void ramfs_close(struct vfs_file *file)
{
    struct ram_inode *n = file->node;
    KASSERT(n->open_count > 0);
    n->open_count--;
    inode_maybe_free(ramfs_of(file->fs), n);
}

static long ramfs_read(struct vfs_file *file, uint64_t offset, void *buffer, size_t size)
{
    struct ram_inode *n = file->node;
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

/* May the file system take one more page of data? */
static bool can_take_data_page(struct ramfs *r, const struct ram_inode *n)
{
    if (r->limits.max_pages != 0 && r->pages_used >= r->limits.max_pages)
        return false;
    if (!account_may(r, n->uid, 0, 1))
        return false;                   /* the owner's share is full (K1012) */
    return !injected_failure(r) && can_take_pages(1);
}

/*
 * Make the page array hold `pages` slots. It grows by doubling (a file
 * written from start to end costs O(log n) copies), never past the 2^20
 * slots of a 4 GiB file (8 MiB), so `slots * sizeof` can't overflow. The
 * array's own pages count against the reserve like any other. False: no
 * memory - then nothing changed, the old array is still the file's.
 */
static bool grow_slots(struct ramfs *r, struct ram_inode *n, size_t pages)
{
    KASSERT(pages <= MAX_FILE_PAGES);
    if (pages <= n->page_slots)
        return true;
    size_t slots = n->page_slots ? n->page_slots : 4;
    while (slots < pages)
        slots *= 2;
    if (slots > MAX_FILE_PAGES)
        slots = MAX_FILE_PAGES;
    if (injected_failure(r) || !can_take_pages(slots * sizeof *n->pages / PAGE_SIZE + 1))
        return false;
    phys_addr_t *grown = kmalloc(slots * sizeof *grown);
    if (grown == NULL)
        return false;
    if (n->page_slots > 0)
        memcpy(grown, n->pages, n->page_slots * sizeof *grown);
    memset(grown + n->page_slots, 0, (slots - n->page_slots) * sizeof *grown);
    kfree(n->pages);
    n->pages = grown;
    n->page_slots = slots;
    return true;
}

/*
 * The file now needs only `pages` slots (truncated): give a page array
 * that is mostly empty back - a sparse file written far out once and cut
 * back would otherwise keep its 8 MiB array for good. Every slot from
 * `pages` on is PHYS_NULL already. No memory for the smaller copy: the
 * big one stays, which is still right.
 */
static void shrink_slots(struct ram_inode *n, size_t pages)
{
    if (n->page_slots <= 4 || pages > n->page_slots / 4)
        return;
    for (size_t i = pages; i < n->page_slots; i++)
        KASSERT(n->pages[i] == PHYS_NULL);
    if (pages == 0) {
        kfree(n->pages);
        n->pages = NULL;
        n->page_slots = 0;
        return;
    }
    size_t slots = 4;
    while (slots < pages)
        slots *= 2;
    phys_addr_t *smaller = kmalloc(slots * sizeof *smaller);
    if (smaller == NULL)
        return;
    memcpy(smaller, n->pages, pages * sizeof *smaller);
    memset(smaller + pages, 0, (slots - pages) * sizeof *smaller);
    kfree(n->pages);
    n->pages = smaller;
    n->page_slots = slots;
}

static long ramfs_write(struct vfs_file *file, uint64_t offset, const void *buffer,
                        size_t size)
{
    struct ramfs *r = ramfs_of(file->fs);
    struct ram_inode *n = file->node;
    if (offset >= MAX_FILE_SIZE)
        return -EFBIG;
    if (size > MAX_FILE_SIZE - offset)
        size = (size_t)(MAX_FILE_SIZE - offset);

    if (size == 0)
        return 0;
    /* Make the page array big enough. offset + size <= MAX_FILE_SIZE
     * (above), so this can't overflow. */
    size_t pages_needed = (size_t)((offset + size + PAGE_SIZE - 1) / PAGE_SIZE);
    if (!grow_slots(r, n, pages_needed))
        return -ENOSPC;

    const uint8_t *in = buffer;
    size_t done = 0;
    while (done < size) {
        uint64_t position = offset + done;
        size_t page = (size_t)(position / PAGE_SIZE), in_page = position % PAGE_SIZE;
        size_t chunk = PAGE_SIZE - in_page;
        if (chunk > size - done)
            chunk = size - done;
        if (n->pages[page] == PHYS_NULL) {
            phys_addr_t fresh = can_take_data_page(r, n) ? pmm_alloc_page_zeroed() : PHYS_NULL;
            if (fresh == PHYS_NULL)
                break;                              /* RAM is "full" */
            n->pages[page] = fresh;
            r->pages_used++;
            account_change(r, n->uid, 0, 1);
        }
        memcpy((uint8_t *)phys_to_virt(n->pages[page]) + in_page, in + done, chunk);
        done += chunk;
    }
    if (done == 0)
        return -ENOSPC;
    if (offset + done > n->size)
        n->size = offset + done;
    stamp(n);
    changed(n);
    return (long)done;
}

static int ramfs_truncate(struct vfs_file *file, uint64_t size)
{
    struct ramfs *r = ramfs_of(file->fs);
    struct ram_inode *n = file->node;
    if (size > MAX_FILE_SIZE)
        return -EFBIG;
    if (size < n->size) {
        size_t keep = (size_t)((size + PAGE_SIZE - 1) / PAGE_SIZE);
        free_pages_from(r, n, keep);
        shrink_slots(n, keep);
        /* Zero the rest of the last kept page: growing again must show
         * zeros, not the old data. */
        if (size % PAGE_SIZE && keep > 0 && keep - 1 < n->page_slots &&
            n->pages[keep - 1] != PHYS_NULL)
            memset((uint8_t *)phys_to_virt(n->pages[keep - 1]) + size % PAGE_SIZE, 0,
                   PAGE_SIZE - size % PAGE_SIZE);
    }
    n->size = size;                 /* growing just makes a hole */
    stamp(n);
    changed(n);
    return 0;
}

static void fill_info(const struct ram_inode *n, struct file_info *out)
{
    out->type = n->type;
    out->attributes = 0;
    out->size = n->type == FILE_TYPE_DIR ? 0 : n->size;
    out->modified = n->modified;
    out->created = n->created;
    out->mode = n->mode;
    out->uid = n->uid;
    out->gid = n->gid;
    out->links = n->links;
}

static int ramfs_readdir(struct vfs_file *file, uint64_t *cookie, struct file_entry *out)
{
    struct ramfs *r = ramfs_of(file->fs);
    struct ram_inode *inode = file->node;
    struct ram_node *dir = inode->dir;
    if (dir == NULL)
        return 0;                   /* (deleted while open: can't happen, -EBUSY) */
    /* The entry wanted is the first whose place is *cookie or more. Start
     * from the one read last (the cursor): reading on, it is the next. */
    struct list_node *head = &dir->children, *at = head->next;
    struct ram_node *cursor = dir->cursor;
    if (*cookie > 0 && cursor != NULL) {
        if (cursor->place < *cookie) {
            at = cursor->sibling.next;
        } else {                    /* another reader, behind this one */
            at = &cursor->sibling;
            while (at->prev != head && entry_of(at->prev)->place >= *cookie) {
                at = at->prev;
                r->readdir_steps++;
            }
        }
    }
    for (; at != head; at = at->next) {
        struct ram_node *c = entry_of(at);
        r->readdir_steps++;
        if (c->place < *cookie)
            continue;               /* (only without a cursor) */
        *cookie = c->place + 1;
        dir->cursor = c;
        if (hidden(r, dir, c))
            continue;
        strlcpy(out->name, c->name, sizeof out->name);
        struct file_info info;
        fill_info(c->inode, &info);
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
    fill_info(n->inode, out);
    return 0;
}

static int ramfs_mkdir(struct filesystem *fs, const char *path)
{
    struct ram_node *parent;
    const char *name;
    int err = place_for(ramfs_of(fs), path, &parent, &name);
    if (err < 0)
        return err;
    return new_node(ramfs_of(fs), name, FILE_TYPE_DIR, parent) ? 0 : -ENOSPC;
}

/* Delete a name: a file's or a link's (unlink), or an empty folder's. */
static int remove_node(struct filesystem *fs, const char *path, bool folder)
{
    int err;
    struct ram_node *n = walk(ramfs_of(fs), path, NULL, NULL, &err);
    if (n == NULL)
        return err;
    struct ram_inode *inode = n->inode;
    if (folder != (inode->type == FILE_TYPE_DIR))
        return folder ? -ENOTDIR : -EISDIR;
    /* Open through this name or any other (one inode): busy - unless
     * this file system lets names of open files go (/dev/shm). */
    if (inode->open_count > 0 && (folder || !ramfs_of(fs)->unlink_open))
        return -EBUSY;
    if (folder && !list_empty(&n->children))
        return -ENOTEMPTY;
    stamp(n->parent->inode);
    free_node(ramfs_of(fs), n);
    return 0;
}

static int ramfs_unlink(struct filesystem *fs, const char *path)
{
    return remove_node(fs, path, false);
}

static int ramfs_rmdir(struct filesystem *fs, const char *path)
{
    return remove_node(fs, path, true);
}

static int ramfs_rename(struct filesystem *fs, const char *from, const char *to)
{
    struct ramfs *r = ramfs_of(fs);
    int err;
    struct ram_node *n = walk(r, from, NULL, NULL, &err);
    if (n == NULL)
        return err;
    if (n->inode->open_count > 0 && !r->unlink_open)
        return -EBUSY;
    struct ram_node *parent;
    const char *name;
    err = place_for(r, to, &parent, &name);
    if (err < 0)
        return err;
    if (parent != n->parent && parent->count >= r->limits.max_entries)
        return -ENOSPC;
    detach(n);
    stamp(n->parent->inode);
    changed(n->parent->inode);
    strlcpy(n->name, name, sizeof n->name);
    attach(parent, n);              /* a new place: at the end */
    stamp(parent->inode);
    changed(parent->inode);
    changed(n->inode);
    return 0;
}

/* Replace (struct fs_ops): nothing here survives a power cut anyway, and
 * the file system lock makes the two steps one - the old name goes, the
 * new file takes it. Checked first, so that neither step can fail after
 * the other is done. Two names of one file: nothing to do (POSIX). */
static int ramfs_replace(struct filesystem *fs, const char *from, const char *to)
{
    struct ramfs *r = ramfs_of(fs);
    int err;
    struct ram_node *n = walk(r, from, NULL, NULL, &err);
    if (n == NULL)
        return err;
    struct ram_node *old = walk(r, to, NULL, NULL, &err);
    if (old == NULL)
        return err;
    if (old->inode == n->inode)
        return 0;
    if (n->inode->type != FILE_TYPE_FILE || old->inode->type != FILE_TYPE_FILE)
        return -EISDIR;
    if (!r->unlink_open && (n->inode->open_count > 0 || old->inode->open_count > 0))
        return -EBUSY;
    stamp(old->parent->inode);
    free_node(r, old);
    return ramfs_rename(fs, from, to);
}

static int ramfs_symlink(struct filesystem *fs, const char *path, const char *target)
{
    struct ram_node *parent;
    const char *name;
    int err = place_for(ramfs_of(fs), path, &parent, &name);
    if (err < 0)
        return err;
    size_t length = strnlen(target, FILE_PATH_MAX);
    if (length == 0 || length >= FILE_PATH_MAX)
        return -EINVAL;
    char *copy = ram_alloc(ramfs_of(fs), length + 1);
    if (copy == NULL)
        return -ENOSPC;
    memcpy(copy, target, length + 1);
    struct ram_node *n = new_node(ramfs_of(fs), name, FILE_TYPE_LINK, parent);
    if (n == NULL) {
        kfree(copy);
        return -ENOSPC;
    }
    n->inode->target = copy;
    n->inode->size = length;
    changed(n->inode);
    return 0;
}

static int ramfs_readlink(struct filesystem *fs, const char *path, char *out, size_t size)
{
    int err;
    struct ram_node *n = walk(ramfs_of(fs), path, NULL, NULL, &err);
    if (n == NULL)
        return err;
    if (n->inode->type != FILE_TYPE_LINK)
        return -EINVAL;
    size_t length = (size_t)n->inode->size;
    if (length + 1 > size)
        return -ERANGE;
    memcpy(out, n->inode->target, length + 1);
    return (int)length;
}

static int ramfs_link(struct filesystem *fs, const char *existing, const char *path)
{
    struct ramfs *r = ramfs_of(fs);
    int err;
    struct ram_node *n = walk(r, existing, NULL, NULL, &err);
    if (n == NULL)
        return err;
    if (n->inode->type != FILE_TYPE_FILE)
        return -EPERM;                      /* never a folder (nor a link) */
    if (n->inode->links >= MAX_LINKS)
        return -EMLINK;
    struct ram_node *parent;
    const char *name;
    err = place_for(r, path, &parent, &name);
    if (err < 0)
        return err;
    return new_name(r, name, n->inode, parent) ? 0 : -ENOSPC;
}

static int ramfs_sync(struct filesystem *fs)
{
    (void)fs;
    return 0;                       /* nothing to write anywhere */
}

/* struct vfs_stamp: every change above is counted (changed()). */
static int ramfs_stamp(struct vfs_file *file, uint64_t *identity, uint64_t *changes)
{
    struct ram_inode *inode = file->node;
    *identity = inode->identity;
    *changes = inode->changes;
    return 0;
}

static int ramfs_statfs(struct filesystem *fs, struct fs_info *out)
{
    struct pmm_stats stats;
    pmm_get_stats(&stats);
    struct ramfs *r = ramfs_of(fs);
    /* What a write can have: the caches' clean pages count (can_take_pages
     * gives them back first). */
    uint64_t takeable = stats.free_pages + reclaim_clean_pages();
    uint64_t available = takeable > RESERVE_PAGES ? takeable - RESERVE_PAGES : 0;
    if (r->limits.max_pages != 0) {
        uint64_t left = r->limits.max_pages > r->pages_used
                            ? r->limits.max_pages - r->pages_used : 0;
        if (available > left)
            available = left;
    }
    memset(out, 0, sizeof *out);
    strlcpy(out->type, "ramfs", sizeof out->type);
    out->block_size = PAGE_SIZE;
    out->free_bytes = available * PAGE_SIZE;
    out->total_bytes = (available + r->pages_used) * PAGE_SIZE;
    return 0;
}

/*
 * Free the tree under (and with) `top`, without recursion: renames can
 * build a folder chain of any depth with short paths (mkdir A; mkdir B;
 * rename A -> B/A; mkdir A; rename B -> A/B; ...), only RAM bounds it, and
 * one stack frame per level overflowed the kernel stack at unmount (audit
 * 9, K1003). Down to a leaf by the first child, free it (free_node takes
 * it out of its parent), back up by the parent pointer: O(nodes), no
 * memory beyond the tree's own links.
 */
static void destroy_tree(struct ramfs *r, struct ram_node *top)
{
    struct ram_node *n = top;
    for (;;) {
        if (!list_empty(&n->children)) {
            n = list_entry(n->children.next, struct ram_node, sibling);
            continue;
        }
        struct ram_node *parent = n == top ? NULL : n->parent;
        free_node(r, n);
        if (parent == NULL)
            return;
        n = parent;
    }
}

static void ramfs_unmount(struct filesystem *fs)
{
    struct ramfs *r = ramfs_of(fs);
    destroy_tree(r, r->root);
    kfree(r->accounts);
    kfree(r);
}

static int ramfs_chmod(struct filesystem *fs, const char *path, uint32_t mode)
{
    int err;
    struct ram_node *n = walk(ramfs_of(fs), path, NULL, NULL, &err);
    if (n == NULL)
        return err;
    if (n->inode->type == FILE_TYPE_LINK)
        return -ELOOP;                      /* a link's mode is always 0777 */
    n->inode->mode = mode;
    n->inode->changed = now();
    n->inode->changed_ns = 0;
    changed(n->inode);
    return 0;
}

static int ramfs_chown(struct filesystem *fs, const char *path, uint32_t uid, uint32_t gid)
{
    int err;
    struct ram_node *n = walk(ramfs_of(fs), path, NULL, NULL, &err);
    if (n == NULL)
        return err;
    /* Root gives the file away: what it holds moves to the new owner. */
    uint64_t pages = 0;
    for (size_t i = 0; i < n->inode->page_slots; i++)
        pages += n->inode->pages[i] != PHYS_NULL;
    account_change(ramfs_of(fs), n->inode->uid, -1, -(int64_t)pages);
    account_change(ramfs_of(fs), uid, 1, (int64_t)pages);
    n->inode->uid = uid;
    n->inode->gid = gid;
    n->inode->changed = now();
    n->inode->changed_ns = 0;
    changed(n->inode);
    return 0;
}

/* The inode SYS_FILE_TIMES is about: `path`'s, or the open file's. */
static struct ram_inode *times_inode(struct filesystem *fs, const char *path,
                                     struct vfs_file *file, int *err)
{
    if (path == NULL)
        return file->node;
    struct ram_node *n = walk(ramfs_of(fs), path, NULL, NULL, err);
    return n != NULL ? n->inode : NULL;
}

static int ramfs_times(struct filesystem *fs, const char *path, struct vfs_file *file,
                       struct file_times *out)
{
    int err = 0;
    struct ram_inode *i = times_inode(fs, path, file, &err);
    if (i == NULL)
        return err;
    memset(out, 0, sizeof *out);
    out->accessed = i->accessed;
    out->accessed_ns = i->accessed_ns;
    out->modified = i->modified;
    out->modified_ns = i->modified_ns;
    out->changed = i->changed;
    out->changed_ns = i->changed_ns;
    out->created = i->created;
    out->created_ns = i->created_ns;
    out->kept = FILE_TIME_ACCESSED | FILE_TIME_MODIFIED | FILE_TIME_CHANGED | FILE_TIME_CREATED;
    return 0;
}

static int ramfs_set_times(struct filesystem *fs, const char *path, struct vfs_file *file,
                           const struct file_times *in)
{
    int err = 0;
    struct ram_inode *i = times_inode(fs, path, file, &err);
    if (i == NULL)
        return err;
    if (in->accessed_ns != FILE_TIME_OMIT) {
        i->accessed = in->accessed;
        i->accessed_ns = in->accessed_ns;
    }
    if (in->modified_ns != FILE_TIME_OMIT) {
        i->modified = in->modified;
        i->modified_ns = in->modified_ns;
    }
    i->changed = in->changed;
    i->changed_ns = in->changed_ns;
    changed(i);
    return 0;
}

static const struct fs_ops ramfs_ops = {
    .open = ramfs_open, .close = ramfs_close, .read = ramfs_read, .write = ramfs_write,
    .truncate = ramfs_truncate, .readdir = ramfs_readdir, .fstat = ramfs_fstat,
    .stat = ramfs_stat, .mkdir = ramfs_mkdir, .unlink = ramfs_unlink,
    .rmdir = ramfs_rmdir, .rename = ramfs_rename, .replace = ramfs_replace, .sync = ramfs_sync,
    .statfs = ramfs_statfs, .unmount = ramfs_unmount,
    .chmod = ramfs_chmod, .chown = ramfs_chown, .times = ramfs_times, .set_times = ramfs_set_times,
    .symlink = ramfs_symlink, .readlink = ramfs_readlink, .link = ramfs_link,
    .stamp = ramfs_stamp,
};

struct filesystem *ramfs_create(uint32_t uid, uint32_t gid, uint32_t mode)
{
    struct filesystem *fs = kzalloc(sizeof *fs);
    struct ramfs *r = kzalloc(sizeof *r);
    struct ram_node *root = NULL;
    if (r != NULL) {
        r->limits = (struct ramfs_limits){ .max_pages = 0, .max_inodes = DEFAULT_MAX_INODES,
                                           .max_entries = DEFAULT_MAX_ENTRIES };
        r->fail_after = -1;
        root = new_node(r, "", FILE_TYPE_DIR, NULL);
    }
    if (fs == NULL || r == NULL || root == NULL) {
        kfree(fs);
        kfree(r);
        if (root != NULL) {
            kfree(root->inode);
            kfree(root);
        }
        return NULL;
    }
    root->inode->uid = uid;
    root->inode->gid = gid;
    root->inode->mode = mode & FILE_MODE_BITS;
    r->root = root;
    vfs_filesystem_init(fs, &ramfs_ops, "ramfs", r);
    fs->one_name = true;                /* one name per entry (vfs.h) */
    return fs;
}

void ramfs_make_private(struct filesystem *fs)
{
    ramfs_of(fs)->private_root = true;
}

void ramfs_unlink_open(struct filesystem *fs)
{
    ramfs_of(fs)->unlink_open = true;
    fs->unnamed_files = true;           /* FILE_UNNAMED too (K246) */
}

int ramfs_set_limits(struct filesystem *fs, const struct ramfs_limits *limits)
{
    if (limits->max_inodes == 0 || limits->max_entries == 0 ||
        limits->max_inodes > DEFAULT_MAX_INODES || limits->max_entries > DEFAULT_MAX_ENTRIES)
        return -EINVAL;
    struct ramfs *r = ramfs_of(fs);
    mutex_lock(&fs->lock);
    r->limits = *limits;
    mutex_unlock(&fs->lock);
    return 0;
}

void ramfs_usage(struct filesystem *fs, uint64_t *pages, uint64_t *inodes)
{
    mutex_lock(&fs->lock);
    *pages = ramfs_of(fs)->pages_used;
    *inodes = ramfs_of(fs)->inodes;
    mutex_unlock(&fs->lock);
}

void ramfs_fail_allocations(struct filesystem *fs, int64_t after)
{
    mutex_lock(&fs->lock);
    ramfs_of(fs)->fail_after = after;
    mutex_unlock(&fs->lock);
}

void ramfs_steps(struct filesystem *fs, uint64_t *readdir_steps, uint64_t *lookup_steps)
{
    mutex_lock(&fs->lock);
    *readdir_steps = ramfs_of(fs)->readdir_steps;
    *lookup_steps = ramfs_of(fs)->lookup_steps;
    mutex_unlock(&fs->lock);
}
