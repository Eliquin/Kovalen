/*
 * apps.c - installed apps: the hash rule, installing, uninstalling, and
 * finishing what a power cut interrupted. apps.h has the formats.
 *
 * THE HASH RULE AND WHY NOTHING CAN BE SWAPPED IN
 * policy.c's exec_policy_open_image opens the program ONCE. For a file in
 * the apps' folder it denies writing to that open file first (the same
 * vfs_deny_write that keeps every running program's file unchanged, K90),
 * then calls apps_check_image, which hashes the program's bytes by reading
 * THAT open file - the one whose page cache the loader then maps. Nobody
 * can write it from before the hash until the program's memory is gone,
 * so the bytes that run are the bytes that were hashed. The other files
 * of the app (its pictures, its data files) are hashed in the same check,
 * by fresh opens: they are root's and read-only to everyone else, so only
 * root could change one after the check - and root can install anyway.
 * Someone with the stick in another computer can change anything; the
 * next start of the program notices (another hash) and refuses it.
 *
 * INSTALLING (apps_begin, apps_commit; the installer is
 * user/programs/kondensar/install.c)
 *   1. begin: a hidden folder in the apps' folder, ".install-NAME-GEN"
 *      (GEN: 16 random hex digits), root's, 0700. The installer, as root,
 *      unpacks the checked package into it.
 *   2. commit: every file and folder there is made root's (folders 0755,
 *      files 0444, the program 0555); a link, a device, a hard-linked
 *      file stop it. Its manifest's hash is computed; the volume synced.
 *   3. The list is written (the security store's atomic replace: the
 *      whole file to "installed-apps.new", synced, renamed): from this
 *      moment NAME is the new install, GEN.
 *   4. An old NAME is renamed ".old-NAME-GEN"; ".install-NAME-GEN" is
 *      renamed NAME (one step); the old one is deleted; synced.
 * A POWER CUT before 3 leaves the old list: the next start (apps_load_store
 * -> recover) deletes the hidden folder - the old app, untouched. After
 * 3, the list names GEN: recover finds ".install-NAME-GEN" still there and
 * does step 4. So the app is the old one or the new one, never half. Until
 * recover has run, nothing can start it: the list is read and recovered
 * when the volume is attached, before anyone is logged in.
 *
 * UNINSTALLING: NAME is renamed ".remove-NAME-GEN", the list written
 * without it, the folder deleted. A cut before the list: recover renames
 * it back (still installed); after: recover deletes it. Data in the homes
 * (~/AppData/NAME) is the installer's business (kept unless asked).
 */
#include "security/apps.h"
#include "security/shell_names.h"
#include "shell/complete.h"
#include "security/security.h"
#include "abi/security.h"
#include "fs/vfs.h"
#include "fs/tree.h"
#include "fs/lock.h"
#include "proc/process.h"
#include "proc/programs.h"
#include "proc/cred.h"
#include "sched/thread.h"
#include "sync/mutex.h"
#include "mm/kheap.h"
#include "lib/blake2b.h"
#include "lib/random.h"
#include "lib/string.h"
#include "lib/format.h"
#include "lib/path_join.h"
#include "lib/errno.h"
#include "lib/klog.h"

static struct mutex apps_mutex = MUTEX_INIT(apps_mutex, "installed apps");
static struct filesystem *apps_fs;             /* NULL: no place for apps  */
static char apps_dir[FILE_PATH_MAX];           /* "/InstalledApps"         */
static struct app_entry table[APPS_MAX];
static size_t table_count;
static bool list_damaged;                      /* the list was refused     */
static int cut_point;
static char refused_name[APPS_NAME_MAX + 1];
static char refused_why[288];
static void cache_drop(const char *name);

void apps_test_cut(int point)
{
    cut_point = point;
}

bool apps_available(void)
{
    mutex_lock(&apps_mutex);
    bool yes = apps_fs != NULL;
    mutex_unlock(&apps_mutex);
    return yes;
}

/* For the test runner (K1311): the place for apps now (to put it back
 * after a test that stopped half-way). dir[FILE_PATH_MAX]. */
bool apps_test_get(struct filesystem **fs_out, char *dir)
{
    mutex_lock(&apps_mutex);
    *fs_out = apps_fs;
    strlcpy(dir, apps_dir, FILE_PATH_MAX);
    mutex_unlock(&apps_mutex);
    return *fs_out != NULL;
}

/* ------------------------------------------------------- file helpers -- */

static int join(char *out, const char *a, const char *b)
{
    return path_join(out, FILE_PATH_MAX, "%s/%s", a, b);
}

/* Delete `path` and everything in it, never following a link (a link is
 * removed as itself; fs/tree.h). As the kernel. A failure is logged here
 * for every caller - most are clean-ups whose leftovers the next start's
 * recover() takes away - and returned. */
static int delete_tree(const char *path)
{
    struct tree_delete how = { APPS_DEPTH_MAX + 2, NULL, NULL, false };
    int err = tree_delete(path, &how);
    if (err < 0 && err != -ENOENT)
        klog_warn("Apps: %s could not be deleted completely (%s); what is left goes at the "
                  "next start", path, error_name(err));
    return err;
}

static bool exists(const char *path)
{
    struct file_info info;
    return vfs_lstat(path, &info) == 0;
}

/* ---------------------------------------------------------- manifest -- */

struct item {
    char    *path;                  /* relative to the app's folder         */
    uint32_t type;
    uint64_t size;
    struct vfs_stamp stamp;         /* at its first look (see THE VERDICT
                                     * CACHE below), if w->stamped         */
};

struct walk {
    const char  *root;              /* the app's folder (absolute)          */
    struct item *items;
    size_t       count, capacity;
    uint64_t     bytes;
    bool         fix;               /* commit: make everything root's       */
    const char  *program;           /* commit: the one file made 0555       */
    /* A check (not commit) takes every item's change stamp before it
     * looks at it; `stamped` stays true while all could be taken. */
    bool         stamped;
    struct vfs_stamp root_stamp;
    char         why[128];
};

/* The first look at `path` (a file or folder, never a link): its change
 * stamp, then what it is (owner, mode, size, links) through the same open
 * - so whatever is judged of it is no older than the stamp. False if the
 * file system has no stamps or it changed kind meanwhile: *info is then
 * left as it was (the caller's lstat). */
static bool first_look(const char *path, bool dir, struct vfs_stamp *stamp,
                       struct file_info *info)
{
    struct vfs_file *file;
    unsigned flags = FILE_READ | FILE_NOFOLLOW | (dir ? FILE_DIRECTORY : 0);
    if (vfs_open(path, flags, &file) < 0)
        return false;
    struct file_info now;
    bool ok = vfs_file_stamp(file, stamp) == 0 && vfs_fstat(file, &now) == 0 &&
              now.type == info->type;
    vfs_close(file);
    if (ok)
        *info = now;
    return ok;
}

static int add_item(struct walk *w, const char *rel, uint32_t type, uint64_t size,
                    const struct vfs_stamp *stamp)
{
    if (w->count == APPS_FILES_MAX) {
        ksnprintf(w->why, sizeof w->why, "more than %u files", APPS_FILES_MAX);
        return -EFBIG;
    }
    if (w->count == w->capacity) {
        size_t capacity = w->capacity ? w->capacity * 2 : 32;
        struct item *bigger = kmalloc(capacity * sizeof *bigger);
        if (bigger == NULL)
            return -ENOMEM;
        if (w->count > 0)
            memcpy(bigger, w->items, w->count * sizeof *bigger);
        kfree(w->items);
        w->items = bigger;
        w->capacity = capacity;
    }
    size_t n = strlen(rel) + 1;
    char *copy = kmalloc(n);
    if (copy == NULL)
        return -ENOMEM;
    memcpy(copy, rel, n);
    w->items[w->count++] = (struct item){ copy, type, size, *stamp };
    return 0;
}

static void walk_free(struct walk *w)
{
    for (size_t i = 0; i < w->count; i++)
        kfree(w->items[i].path);
    kfree(w->items);
    w->items = NULL;
    w->count = w->capacity = 0;
}

/* Everything below w->root/rel ("" for the folder itself), as the kernel. */
static int walk_dir(struct walk *w, const char *rel, int depth)
{
    if (depth >= APPS_DEPTH_MAX) {
        ksnprintf(w->why, sizeof w->why, "folders deeper than %d", APPS_DEPTH_MAX);
        return -EFBIG;
    }
    char *dir_path = kmalloc(FILE_PATH_MAX);
    char *child_rel = kmalloc(FILE_PATH_MAX);
    char *child_abs = kmalloc(FILE_PATH_MAX);
    struct file_entry *entry = kmalloc(sizeof *entry);
    struct vfs_file *dir = NULL;
    int err = dir_path && child_rel && child_abs && entry ? 0 : -ENOMEM;
    if (err == 0)
        err = rel[0] ? join(dir_path, w->root, rel)
                     : (strlcpy(dir_path, w->root, FILE_PATH_MAX), 0);
    if (err == 0)
        err = vfs_open(dir_path, FILE_READ | FILE_DIRECTORY | FILE_NOFOLLOW, &dir);
    /* (This folder's stamp was taken at its first look, before its
     * entries are read here: by its parent, or manifest_hash for the
     * app's folder.) */
    while (err == 0) {
        int r = vfs_readdir(dir, entry);
        if (r <= 0) {
            err = r;
            break;
        }
        size_t length = strlen(entry->name);
        if (!apps_part_ok(entry->name, length)) {
            ksnprintf(w->why, sizeof w->why, "a name that can't be in an app");
            err = -EINVAL;
            break;
        }
        /* (APPS_ENTRY_PATH_MAX + 1 < FILE_PATH_MAX: a manifest's path.) */
        int made = rel[0] ? path_join(child_rel, APPS_ENTRY_PATH_MAX + 1, "%s/%s", rel,
                                      entry->name)
                          : path_join(child_rel, APPS_ENTRY_PATH_MAX + 1, "%s", entry->name);
        if (made < 0 || (err = join(child_abs, w->root, child_rel)) < 0) {
            ksnprintf(w->why, sizeof w->why, "a path longer than %d bytes", APPS_ENTRY_PATH_MAX);
            err = -ENAMETOOLONG;
            break;
        }
        struct file_info info;
        if ((err = vfs_lstat(child_abs, &info)) < 0)
            break;
        if (info.type != FILE_TYPE_DIR && info.type != FILE_TYPE_FILE) {
            ksnprintf(w->why, sizeof w->why, "%s is a link", child_rel);
            err = -EINVAL;
            break;
        }
        struct vfs_stamp stamp = { 0, 0, 0 };
        if (w->stamped && !first_look(child_abs, info.type == FILE_TYPE_DIR, &stamp, &info))
            w->stamped = false;
        if (info.type == FILE_TYPE_FILE && info.links > 1) {
            ksnprintf(w->why, sizeof w->why, "%s has another name (a hard link)", child_rel);
            err = -EINVAL;
            break;
        }
        if (w->fix) {
            uint32_t mode = info.type == FILE_TYPE_DIR ? 0755
                          : strcmp(child_rel, w->program) == 0 ? 0555 : 0444;
            if ((err = vfs_chown(child_abs, UID_ROOT, GID_ROOT)) < 0 ||
                (err = vfs_chmod(child_abs, mode)) < 0)
                break;
        } else if (info.uid != UID_ROOT || (info.mode & 022) != 0) {
            ksnprintf(w->why, sizeof w->why, "%s is not root's read-only file", child_rel);
            err = -EINVAL;
            break;
        }
        if (info.type == FILE_TYPE_FILE) {
            w->bytes += info.size;
            if (w->bytes > APPS_BYTES_MAX) {
                ksnprintf(w->why, sizeof w->why, "more than %lu MiB",
                          (uint64_t)(APPS_BYTES_MAX >> 20));
                err = -EFBIG;
                break;
            }
        }
        if ((err = add_item(w, child_rel, info.type, info.size, &stamp)) < 0)
            break;
        if (info.type == FILE_TYPE_DIR && (err = walk_dir(w, child_rel, depth + 1)) < 0)
            break;
    }
    if (dir != NULL)
        vfs_close(dir);
    kfree(dir_path);
    kfree(child_rel);
    kfree(child_abs);
    kfree(entry);
    return err;
}

static void sort_items(struct item *items, size_t n)
{
    /* Shell sort (Ciura's gaps): small, no recursion, no extra memory. */
    static const size_t gaps[] = { 701, 301, 132, 57, 23, 10, 4, 1 };
    for (size_t g = 0; g < sizeof gaps / sizeof gaps[0]; g++) {
        size_t gap = gaps[g];
        for (size_t i = gap; i < n; i++) {
            struct item t = items[i];
            size_t j = i;
            for (; j >= gap && strcmp(items[j - gap].path, t.path) > 0; j -= gap)
                items[j] = items[j - gap];
            items[j] = t;
        }
    }
}

/* BLAKE2b of `size` bytes of `file` from its start: exactly that many
 * (a file that is shorter or longer now: -EIO). */
static int hash_open_file(struct vfs_file *file, uint64_t size, uint8_t out[64])
{
    /* 128 KiB a read: the page cache fills at most 32 pages (128 KiB,
     * mm/page_cache.c FILL_RUN_PAGES) per miss, so a cold app is read in
     * runs that long instead of 16 KiB ones - 8 times fewer device
     * requests on a USB stick (K621). The buffer is the kernel heap's,
     * freed below; it holds only the app's own bytes. A smaller file
     * gets a buffer just its size (whole pages, plus one so the read
     * that finds the end has room): up to 64 KiB the heap keeps freed
     * blocks mapped (mm/kheap.c KEPT_MAX_PAGES), so an app of many small
     * files doesn't map, unmap and shoot down the TLB once per file
     * (security review K721). */
    enum { CHUNK = 128 * 1024 };
    uint64_t want = size < CHUNK ? (size + 1 + 4095) & ~(uint64_t)4095 : CHUNK;
    if (want > CHUNK)
        want = CHUNK;
    size_t chunk = (size_t)want;
    uint8_t *buffer = kmalloc(chunk);
    if (buffer == NULL)
        return -ENOMEM;
    struct blake2b s;
    blake2b_init(&s);
    uint64_t done = 0;
    int err = 0;
    for (;;) {
        long n = vfs_pread(file, done, buffer, chunk);
        if (n < 0) {
            err = (int)n;
            break;
        }
        if (n == 0)
            break;
        done += (uint64_t)n;
        if (done > size) {
            err = -EIO;
            break;
        }
        blake2b_update(&s, buffer, (size_t)n);
    }
    kfree(buffer);
    if (err == 0 && done != size)
        err = -EIO;
    blake2b_final(&s, out);
    return err;
}

static void hex64(const uint8_t *bytes, char *out)
{
    static const char digits[] = "0123456789abcdef";
    for (int i = 0; i < 64; i++) {
        out[2 * i] = digits[bytes[i] >> 4];
        out[2 * i + 1] = digits[bytes[i] & 15];
    }
    out[128] = '\0';
}

/* A text that grows (the manifest kept as the app's record). `failed`:
 * memory ran out, the text is incomplete (and is not kept). */
struct text {
    char  *data;
    size_t length, capacity;
    bool   failed;
};

static void text_add(struct text *t, const char *s, size_t n)
{
    if (t->failed)
        return;
    if (t->length + n + 1 > t->capacity) {
        size_t capacity = t->capacity ? t->capacity : 4096;
        while (t->length + n + 1 > capacity)
            capacity *= 2;
        char *bigger = kmalloc(capacity);
        if (bigger == NULL) {
            t->failed = true;
            return;
        }
        if (t->length > 0)
            memcpy(bigger, t->data, t->length);
        kfree(t->data);
        t->data = bigger;
        t->capacity = capacity;
    }
    memcpy(t->data + t->length, s, n);
    t->length += n;
    t->data[t->length] = '\0';
}

/*
 * The manifest's hash of the app folder `root` (apps.h, THE MANIFEST).
 * `image`: the program's open file, and `program` its path inside the
 * folder - its bytes are hashed through that open file, which must be
 * the file at that path. With `fix`, everything is made root's first
 * (commit). Fills `why` on refusal. `walk_out` (a check): every item's
 * change stamp is taken at its first look, and the walk handed back
 * there (walk_free it) if all could be - for the verdict cache.
 * `record` (commit): the manifest's text is added to it too (THE RECORD).
 */
static int manifest_hash(const char *root, const char *program, struct vfs_file *image,
                         bool fix, uint8_t out[64], bool *has_program, char *why, size_t why_size,
                         struct walk *walk_out, struct text *record)
{
    struct walk w = { .root = root, .fix = fix, .program = program,
                      .stamped = walk_out != NULL && !fix };
    struct file_info info;
    int err = vfs_lstat(root, &info);
    if (err == 0 && info.type != FILE_TYPE_DIR)
        err = -ENOTDIR;
    if (err == 0 && w.stamped && !first_look(root, true, &w.root_stamp, &info))
        w.stamped = false;
    if (err == 0 && !fix && (info.uid != UID_ROOT || (info.mode & 022) != 0)) {
        ksnprintf(w.why, sizeof w.why, "its folder is not root's read-only folder");
        err = -EINVAL;
    }
    if (err == 0 && fix) {
        if ((err = vfs_chown(root, UID_ROOT, GID_ROOT)) == 0)
            err = vfs_chmod(root, 0755);
    }
    if (err == 0)
        err = walk_dir(&w, "", 0);
    if (err == 0)
        sort_items(w.items, w.count);
    *has_program = false;
    struct blake2b s;
    blake2b_init(&s);
    blake2b_update(&s, APPS_MANIFEST_HEADER "\n", sizeof APPS_MANIFEST_HEADER);
    if (record != NULL)
        text_add(record, APPS_MANIFEST_HEADER "\n", sizeof APPS_MANIFEST_HEADER);
    char *line = kmalloc(FILE_PATH_MAX + 200);
    char *path = kmalloc(FILE_PATH_MAX);
    if (err == 0 && (line == NULL || path == NULL))
        err = -ENOMEM;
    for (size_t i = 0; err == 0 && i < w.count; i++) {
        const struct item *it = &w.items[i];
        size_t n;
        if (it->type == FILE_TYPE_DIR) {
            n = (size_t)ksnprintf(line, FILE_PATH_MAX + 200, "d\t%s\n", it->path);
        } else {
            uint8_t digest[64];
            char hex[129];
            bool is_program = strcmp(it->path, program) == 0;
            struct vfs_file *file = NULL;
            if ((err = join(path, root, it->path)) < 0)
                break;
            err = vfs_open(path, FILE_READ | FILE_NOFOLLOW, &file);
            if (err < 0)
                break;
            if (is_program) {
                *has_program = true;
                if (image != NULL && vfs_file_identity(file) != vfs_file_identity(image)) {
                    ksnprintf(w.why, sizeof w.why, "%s is not the program being started",
                              it->path);
                    err = -EINVAL;
                }
            }
            struct file_info now;
            struct vfs_file *source = is_program && image != NULL ? image : file;
            if (err == 0)
                err = vfs_fstat(source, &now);
            if (err == 0)
                err = hash_open_file(source, now.size, digest);
            vfs_close(file);
            if (err < 0)
                break;
            hex64(digest, hex);
            n = (size_t)ksnprintf(line, FILE_PATH_MAX + 200, "f\t%lu\t%s\t%s\n", now.size, hex,
                                  it->path);
        }
        blake2b_update(&s, line, n);
        if (record != NULL)
            text_add(record, line, n);
    }
    blake2b_final(&s, out);
    if (err < 0 && why != NULL) {
        if (w.why[0] != '\0')
            strlcpy(why, w.why, why_size);
        else
            ksnprintf(why, why_size, "%s", error_name(err));
    }
    kfree(line);
    kfree(path);
    if (err == 0 && w.stamped && walk_out != NULL) {
        *walk_out = w;                  /* the caller frees it */
        return 0;
    }
    walk_free(&w);
    return err;
}

/* -------------------------------------------------------- the list -- */

/* apps_mutex held: write `entries` as the list. */
static int save_list(const struct app_entry *entries, size_t count)
{
    size_t size = apps_list_size(count);
    char *text = kmalloc(size);
    if (text == NULL)
        return -ENOMEM;
    size_t n = apps_list_format(text, size, entries, count);
    int err = n == 0 ? -EFBIG : security_store_replace(APPS_LIST_FILE, text, n);
    kfree(text);
    return err;
}

static long find(const struct app_entry *entries, size_t count, const char *name)
{
    for (size_t i = 0; i < count; i++)
        if (strcmp(entries[i].name, name) == 0)
            return (long)i;
    return -1;
}

/* ------------------------------------------------------- the records -- */

/*
 * THE RECORD (debt K226). The list keeps one hash per app, so a refusal
 * can't say WHICH files changed: the hash rule stops at the first thing
 * it can't accept, and a changed byte is only a different hash. So the
 * manifest itself - its text, every path with its size and hash - is
 * kept too, as APPS_RECORDS/NAME in the apps' folder (root's, read-only),
 * written by apps_commit right after the list. It is NOT trusted for
 * anything: `apps check` (apps_check_files) uses it only if its BLAKE2b
 * is the list's hash for NAME, which makes it exactly the manifest that
 * was installed - an old one (a power cut between the list and the
 * record), a damaged or forged one is simply not used, and the check
 * then says the record can't tell. The hash rule never reads it.
 * Records of apps no longer on the list go at the next start (recover).
 */

/* apps_mutex held: "APPS_DIR/APPS_RECORDS" and, with `name`, "/NAME"
 * (`suffix` after it, may be ""). */
static int record_path(char *out, const char *name, const char *suffix)
{
    return name == NULL
           ? path_join(out, FILE_PATH_MAX, "%s/%s", apps_dir, APPS_RECORDS)
           : path_join(out, FILE_PATH_MAX, "%s/%s/%s%s", apps_dir, APPS_RECORDS, name, suffix);
}

/* apps_mutex held, as the kernel: keep `text` as NAME's record (written
 * to NAME.new - an app's name has no '.' - then renamed over it). */
static int keep_record(const char *name, const char *text, size_t length)
{
    char *dir = kmalloc(FILE_PATH_MAX), *path = kmalloc(FILE_PATH_MAX),
         *fresh = kmalloc(FILE_PATH_MAX);
    int err = dir && path && fresh ? 0 : -ENOMEM;
    if (err == 0)
        err = record_path(dir, NULL, "");
    if (err == 0)
        err = record_path(path, name, "");
    if (err == 0)
        err = record_path(fresh, name, ".new");
    struct file_info info;
    if (err == 0 && vfs_lstat(dir, &info) < 0) {
        if ((err = vfs_mkdir(dir)) == 0 && (err = vfs_chown(dir, UID_ROOT, GID_ROOT)) == 0)
            err = vfs_chmod(dir, 0755);
    } else if (err == 0 && info.type != FILE_TYPE_DIR) {
        err = -ENOTDIR;
    }
    struct vfs_file *file = NULL;
    if (err == 0 && exists(fresh))
        vfs_unlink(fresh);
    if (err == 0)
        err = vfs_open(fresh, FILE_WRITE | FILE_CREATE | FILE_EXCLUSIVE | FILE_NOFOLLOW, &file);
    if (err == 0) {
        long n = vfs_write(file, text, length);
        if (n >= 0 && (size_t)n != length)
            n = -EIO;
        vfs_close(file);
        err = n < 0 ? (int)n : 0;
        if (err == 0 && (err = vfs_chown(fresh, UID_ROOT, GID_ROOT)) == 0)
            err = vfs_chmod(fresh, 0444);
        if (err == 0 && exists(path))
            err = vfs_unlink(path);
        if (err == 0)
            err = vfs_rename(fresh, path);
        if (err < 0)
            vfs_unlink(fresh);
    }
    if (err == 0)
        err = vfs_sync_path(dir);
    kfree(dir);
    kfree(path);
    kfree(fresh);
    return err;
}

/* apps_mutex held, as the kernel: NAME's record goes. */
static void drop_record(const char *name)
{
    char *path = kmalloc(FILE_PATH_MAX);
    if (path != NULL && record_path(path, name, "") == 0 && exists(path))
        vfs_unlink(path);
    kfree(path);
}

/* apps_mutex held, as the kernel: records of apps not on the list (and
 * a NAME.new a cut left) go. */
static void prune_records(void)
{
    char *dir = kmalloc(FILE_PATH_MAX), *path = kmalloc(FILE_PATH_MAX);
    struct file_entry *entry = kmalloc(sizeof *entry);
    struct vfs_file *folder = NULL;
    if (dir == NULL || path == NULL || entry == NULL || record_path(dir, NULL, "") < 0 ||
        vfs_open(dir, FILE_READ | FILE_DIRECTORY | FILE_NOFOLLOW, &folder) < 0) {
        kfree(dir);
        kfree(path);
        kfree(entry);
        return;
    }
    /* The names first, then the deleting (as recover does). */
    enum { MAX_STALE = 16 };
    char (*stale)[FILE_NAME_MAX] = kmalloc(MAX_STALE * FILE_NAME_MAX);
    size_t count = 0;
    while (stale != NULL && count < MAX_STALE && vfs_readdir(folder, entry) == 1)
        if (find(table, table_count, entry->name) < 0)
            strlcpy(stale[count++], entry->name, FILE_NAME_MAX);
    vfs_close(folder);
    for (size_t i = 0; i < count; i++)
        if (join(path, dir, stale[i]) == 0)
            delete_tree(path);
    kfree(stale);
    kfree(dir);
    kfree(path);
    kfree(entry);
}

/* Is the store on the apps' file system? (Both on the encrypted homes.) */
static bool store_is_ours(void)
{
    struct filesystem *fs;
    char *mount = kmalloc(FILE_PATH_MAX), *folder = kmalloc(FILE_PATH_MAX);
    bool ours = false;
    if (mount != NULL && folder != NULL)
        ours = security_store_test_get(&fs, mount, folder) && fs == apps_fs && apps_fs != NULL;
    kfree(mount);
    kfree(folder);
    return ours;
}

/* ".install-NAME-GEN" -> NAME and GEN (the GEN has no '-'). */
static bool split_hidden(const char *entry, const char *prefix, char *name, char *gen)
{
    size_t p = strlen(prefix);
    if (strncmp(entry, prefix, p) != 0)
        return false;
    const char *rest = entry + p;
    const char *dash = strrchr(rest, '-');
    if (dash == NULL || (size_t)(dash - rest) > APPS_NAME_MAX)
        return false;
    memcpy(name, rest, (size_t)(dash - rest));
    name[dash - rest] = '\0';
    if (strlen(dash + 1) > APPS_GEN_DIGITS)
        return false;
    strlcpy(gen, dash + 1, APPS_GEN_DIGITS + 1);
    return apps_name_ok(name) && apps_gen_ok(gen);
}

/* apps_mutex held, as the kernel: ".install-NAME-GEN" becomes NAME (step
 * 4 at the top). */
static int finish_install(const char *name, const char *gen)
{
    char *app = kmalloc(FILE_PATH_MAX), *staging = kmalloc(FILE_PATH_MAX),
         *old = kmalloc(FILE_PATH_MAX);
    int err = app && staging && old ? 0 : -ENOMEM;
    if (err == 0 &&
        (path_join(app, FILE_PATH_MAX, "%s/%s", apps_dir, name) < 0 ||
         path_join(staging, FILE_PATH_MAX, "%s/.install-%s-%s", apps_dir, name, gen) < 0 ||
         path_join(old, FILE_PATH_MAX, "%s/.old-%s-%s", apps_dir, name, gen) < 0))
        err = -ENAMETOOLONG;
    if (err == 0 && exists(app)) {
        if (exists(old))
            delete_tree(old);
        err = vfs_rename(app, old);
    }
    if (err == 0)
        err = vfs_rename(staging, app);
    if (err == 0 && exists(old))
        delete_tree(old);
    if (err == 0)
        err = vfs_sync_path(app);
    kfree(app);
    kfree(staging);
    kfree(old);
    return err;
}

/* apps_mutex held, as the kernel: what a cut install or uninstall left
 * (see the top). */
static void recover(void)
{
    struct vfs_file *dir;
    if (vfs_open(apps_dir, FILE_READ | FILE_DIRECTORY | FILE_NOFOLLOW, &dir) < 0)
        return;
    /* The names first (changing a folder while reading it could skip). */
    enum { MAX_HIDDEN = 32 };
    char (*hidden)[FILE_NAME_MAX] = kmalloc(MAX_HIDDEN * FILE_NAME_MAX);
    struct file_entry *entry = kmalloc(sizeof *entry);
    size_t count = 0;
    while (hidden != NULL && entry != NULL && count < MAX_HIDDEN &&
           vfs_readdir(dir, entry) == 1)
        if (entry->name[0] == '.')
            strlcpy(hidden[count++], entry->name, FILE_NAME_MAX);
    vfs_close(dir);
    kfree(entry);
    char name[APPS_NAME_MAX + 1], gen[APPS_GEN_DIGITS + 1];
    char *path = kmalloc(FILE_PATH_MAX), *app = kmalloc(FILE_PATH_MAX);
    for (int pass = 0; pass < 2 && path != NULL && app != NULL && hidden != NULL; pass++) {
        for (size_t i = 0; i < count; i++) {
            if (join(path, apps_dir, hidden[i]) < 0 || !exists(path))
                continue;
            long at;
            if (pass == 0 && split_hidden(hidden[i], ".install-", name, gen)) {
                at = find(table, table_count, name);
                if (at >= 0 && strcmp(table[at].gen, gen) == 0) {
                    int err = finish_install(name, gen);
                    klog_warn("Apps: finished installing %s, cut short before (%s)", name,
                              err < 0 ? error_name(err) : "done");
                } else {
                    klog_info("Apps: an unfinished install of %s removed", name);
                    delete_tree(path);
                }
            } else if (pass == 0 && split_hidden(hidden[i], ".remove-", name, gen)) {
                at = find(table, table_count, name);
                if (at >= 0 && strcmp(table[at].gen, gen) == 0 &&
                    join(app, apps_dir, name) == 0 && !exists(app)) {
                    klog_warn("Apps: an uninstall of %s cut short: it stays installed", name);
                    vfs_rename(path, app);
                } else {
                    delete_tree(path);
                }
            } else if (pass == 1 && (strncmp(hidden[i], ".old-", 5) == 0 ||
                                     strncmp(hidden[i], ".install-", 9) == 0 ||
                                     strncmp(hidden[i], ".remove-", 8) == 0)) {
                delete_tree(path);
            }
        }
    }
    vfs_sync_path(apps_dir);
    kfree(path);
    kfree(app);
    kfree(hidden);
}

void apps_load_store(void)
{
    mutex_lock(&apps_mutex);
    cache_drop(NULL);
    table_count = 0;
    list_damaged = false;
    if (apps_fs == NULL || !store_is_ours()) {
        mutex_unlock(&apps_mutex);
        return;
    }
    void *data;
    size_t size;
    int err = security_store_read(APPS_LIST_FILE, apps_list_size(APPS_MAX), &data, &size);
    if (err == 0) {
        size_t count = 0;
        struct app_entry *parsed = kmalloc(sizeof table);
        err = parsed == NULL ? -ENOMEM : apps_list_parse(data, size, parsed, &count);
        /* Whole: it parses AND ends with the end line (K500). A prefix
         * cut between two lines parses too - fewer apps - so parsing
         * alone can't tell a whole save from a cut one. */
        bool whole = err == 0 && apps_list_complete(data, size);
        kfree(data);
        /* An unfinished first save (K426): whole, it becomes the list;
         * cut short, it is kept aside, and no app was installed yet, as
         * before that save (the apps' folders are recovered below). When
         * `installed-apps` itself was read (settle: 0), the end line
         * doesn't matter: a list from before K500 has none. apps_mutex
         * is held from the read to here: no save of the list (all under
         * it) runs in between, so what is settled is what was read. */
        unsigned number = 0;
        if (err != -ENOMEM && security_store_settle(APPS_LIST_FILE, whole, &number) == 1 &&
            !whole) {
            klog_warn("Apps: an unfinished first save of the list was kept aside "
                      "(%s.unfinished-%u)", APPS_LIST_FILE, number);
            err = -ENOENT;
        }
        if (err == 0) {
            memcpy(table, parsed, count * sizeof table[0]);
            table_count = count;
        }
        kfree(parsed);
    }
    if (err == -ENOENT) {
        klog_info("Apps: no app installed yet (%s)", apps_dir);
    } else if (err < 0) {
        list_damaged = true;
        klog_fail("Apps: the list of installed apps is damaged (%s): no installed app runs "
                  "until one is installed again", error_name(err));
    } else {
        klog_ok("Apps: %lu installed app(s) in %s", (uint64_t)table_count, apps_dir);
    }
    struct cred saved = cred_begin_system_work();
    recover();
    if (!list_damaged)
        prune_records();            /* (a damaged list: they wait for it) */
    cred_end_system_work(saved);
    mutex_unlock(&apps_mutex);
}

void apps_attach(struct filesystem *fs, const char *dir)
{
    mutex_lock(&apps_mutex);
    cache_drop(NULL);
    apps_fs = fs;
    strlcpy(apps_dir, dir, sizeof apps_dir);
    table_count = 0;
    mutex_unlock(&apps_mutex);
}

void apps_detach(void)
{
    mutex_lock(&apps_mutex);
    cache_drop(NULL);
    apps_fs = NULL;
    apps_dir[0] = '\0';
    table_count = 0;
    mutex_unlock(&apps_mutex);
}

/* ------------------------------------------------- the verdict cache -- */

/*
 * THE VERDICT CACHE (debt K223). Hashing a whole app at every start takes
 * seconds for a big one on a USB stick. So a "yes" is kept, per app,
 * with the change stamp (fs/vfs.h, struct vfs_stamp) of everything that
 * went into it: the app's folder and every folder and file in it, each
 * taken BEFORE anything of that item was looked at or read (first_look).
 * It is kept only if, after the hash, every stamp still holds - nothing
 * changed while the app was read. The next start of the same install
 * (the same NAME, GEN, program and hash on the list) opens every one of
 * those paths again, never following a link, and the "yes" stands only
 * if each is the same file (identity) with the same change count, on the
 * same mount of the same file system (serial), the program is the very
 * file being started, and no file of the app is open for writing (a
 * shared mapping changes the page cache before the file). Anything else:
 * the cached "yes" goes and the whole app is hashed, as before. A "no" is
 * never kept.
 *
 * Why that is the same verdict: every change to a file - its bytes, size,
 * owner, mode, link count - counts up its change count, and every change
 * to a folder's entries (a name added, removed or renamed: a file swapped
 * for another, a link put in) counts up the folder's. The count belongs
 * to the FILE, not to a path, so a change made through another name - a
 * hard link (which also changes the link count the rule refuses), a
 * symbolic link, a bind mount, the file system's own mount path - is the
 * same change. A file system mounted over a folder of the app answers
 * with another serial. Size and time are not used at all: an edit that
 * keeps both is still a change. What the stamps can't see is a write that
 * bypasses the driver: the volume changed in another computer (that
 * needs an unmount, and a new mount has another serial), a check or
 * repair (vfs_with_filesystem: another serial), raw writes to a mounted
 * disk (the disk tools refuse a disk in use; programs have no raw
 * device), or a disk that answers reads dishonestly - which the hash at
 * every start could not stop either, as the loader reads pages after it.
 * Only file systems that keep counts take part (ext4: its i_version,
 * counted at every inode store; the RAM file system); FAT, exFAT and NTFS
 * have none, and apps live only on the ext4 homes volume anyway.
 *
 * Dropped: all of it at an attach, a detach or a reload of the list; an
 * app's at its install, update or uninstall; the least recently used
 * when the cache would grow past CACHE_BUDGET bytes.
 */
#define CACHE_BUDGET (1u << 20)

struct cached_item {
    uint32_t path;                  /* offset in names ("" = the folder)    */
    bool     dir;
    struct vfs_stamp stamp;
};

struct cached_app {
    bool     used;
    char     name[APPS_NAME_MAX + 1];
    char     gen[APPS_GEN_DIGITS + 1];
    char     program[APPS_PROGRAM_MAX + 1];
    uint8_t  hash[64];
    struct filesystem *fs;
    struct cached_item *items;
    size_t   count;
    char    *names;
    size_t   bytes;
    uint64_t last_used;
};

static struct cached_app cache[APPS_MAX];      /* all under apps_mutex     */
static size_t cache_bytes;
static uint64_t cache_clock;
static uint64_t hashes_done;                    /* apps_test_hashes         */

static void cache_free(struct cached_app *c)
{
    if (!c->used)
        return;
    cache_bytes -= c->bytes;
    kfree(c->items);
    kfree(c->names);
    memset(c, 0, sizeof *c);
}

/* apps_mutex held: forget NAME's verdict (NULL: every one). */
static void cache_drop(const char *name)
{
    for (size_t i = 0; i < APPS_MAX; i++)
        if (cache[i].used && (name == NULL || strcmp(cache[i].name, name) == 0))
            cache_free(&cache[i]);
}

static void cache_discard(struct cached_app *c)
{
    kfree(c->items);
    kfree(c->names);
    kfree(c);
}

/* A new entry from a check's walk (every item stamped), not kept yet. */
static struct cached_app *cache_build(const struct walk *w, const struct app_entry *e,
                                      struct filesystem *fs)
{
    size_t names = 1;
    for (size_t i = 0; i < w->count; i++)
        names += strlen(w->items[i].path) + 1;
    size_t count = w->count + 1;
    size_t bytes = names + count * sizeof(struct cached_item);
    if (bytes > CACHE_BUDGET)
        return NULL;                    /* an app this big is hashed each time */
    struct cached_app *c = kzalloc(sizeof *c);
    if (c == NULL)
        return NULL;
    c->items = kmalloc(count * sizeof *c->items);
    c->names = kmalloc(names);
    if (c->items == NULL || c->names == NULL) {
        cache_discard(c);
        return NULL;
    }
    strlcpy(c->name, e->name, sizeof c->name);
    strlcpy(c->gen, e->gen, sizeof c->gen);
    strlcpy(c->program, e->program, sizeof c->program);
    memcpy(c->hash, e->hash, 64);
    c->fs = fs;
    c->count = count;
    c->bytes = bytes;
    c->names[0] = '\0';
    c->items[0] = (struct cached_item){ 0, true, w->root_stamp };
    size_t at = 1;
    for (size_t i = 0; i < w->count; i++) {
        size_t n = strlen(w->items[i].path) + 1;
        memcpy(c->names + at, w->items[i].path, n);
        c->items[i + 1] = (struct cached_item){ (uint32_t)at, w->items[i].type == FILE_TYPE_DIR,
                                                w->items[i].stamp };
        at += n;
    }
    return c;
}

/* As the kernel: is every item of `c` (the app in folder `root`) still
 * the file it was, unchanged, none open for writing - and its program the
 * open file `image`? */
static bool cache_still_true(const struct cached_app *c, const char *root,
                             struct vfs_file *image)
{
    char *path = kmalloc(FILE_PATH_MAX);
    bool same = path != NULL && c->count > 0;
    for (size_t i = 0; same && i < c->count; i++) {
        const struct cached_item *it = &c->items[i];
        const char *rel = c->names + it->path;
        if (rel[0] == '\0')
            strlcpy(path, root, FILE_PATH_MAX);
        else if (join(path, root, rel) < 0)
            same = false;
        struct vfs_file *file;
        unsigned flags = FILE_READ | FILE_NOFOLLOW | (it->dir ? FILE_DIRECTORY : 0);
        if (!same || vfs_open(path, flags, &file) < 0) {
            same = false;
            break;
        }
        struct vfs_stamp now;
        same = vfs_file_stamp(file, &now) == 0 && now.serial == it->stamp.serial &&
               now.identity == it->stamp.identity && now.changes == it->stamp.changes &&
               (file->type == FILE_TYPE_DIR) == it->dir && !vfs_file_has_writers(file);
        if (same && !it->dir && strcmp(rel, c->program) == 0)
            same = file->fs == image->fs && vfs_file_identity(file) == vfs_file_identity(image);
        vfs_close(file);
    }
    kfree(path);
    return same;
}

/* apps_mutex held: the cached "yes" for the install `e` (its folder
 * `root`), if there is one and it still holds; one that doesn't goes. */
static bool cache_says_yes(const struct app_entry *e, const char *root, struct vfs_file *image)
{
    for (size_t i = 0; i < APPS_MAX; i++) {
        struct cached_app *c = &cache[i];
        if (!c->used || strcmp(c->name, e->name) != 0)
            continue;
        bool yes = c->fs == apps_fs && c->fs == image->fs && strcmp(c->gen, e->gen) == 0 &&
                   strcmp(c->program, e->program) == 0 && memcmp(c->hash, e->hash, 64) == 0;
        if (yes) {
            struct cred saved = cred_begin_system_work();
            yes = cache_still_true(c, root, image);
            cred_end_system_work(saved);
        }
        if (!yes) {
            cache_free(c);
            return false;
        }
        c->last_used = ++cache_clock;
        return true;
    }
    return false;
}

/* apps_mutex held: keep `fresh` (taken over) if its install is still the
 * one on the list and every stamp still holds. */
static void cache_keep(struct cached_app *fresh, const char *root, struct vfs_file *image)
{
    long at = find(table, table_count, fresh->name);
    bool keep = apps_fs != NULL && fresh->fs == apps_fs && at >= 0 &&
                strcmp(table[at].gen, fresh->gen) == 0 &&
                strcmp(table[at].program, fresh->program) == 0 &&
                memcmp(table[at].hash, fresh->hash, 64) == 0;
    if (keep) {
        struct cred saved = cred_begin_system_work();
        keep = cache_still_true(fresh, root, image);
        cred_end_system_work(saved);
    }
    if (!keep) {
        cache_discard(fresh);
        return;
    }
    cache_drop(fresh->name);
    while (cache_bytes + fresh->bytes > CACHE_BUDGET) {
        struct cached_app *oldest = NULL;
        for (size_t i = 0; i < APPS_MAX; i++)
            if (cache[i].used && (oldest == NULL || cache[i].last_used < oldest->last_used))
                oldest = &cache[i];
        if (oldest == NULL)
            break;
        cache_free(oldest);
    }
    for (size_t i = 0; i < APPS_MAX; i++) {
        if (!cache[i].used) {
            cache[i] = *fresh;
            cache[i].used = true;
            cache[i].last_used = ++cache_clock;
            cache_bytes += cache[i].bytes;
            kfree(fresh);               /* its arrays are the entry's now */
            return;
        }
    }
    cache_discard(fresh);
}

uint64_t apps_test_hashes(void)
{
    mutex_lock(&apps_mutex);
    uint64_t n = hashes_done;
    mutex_unlock(&apps_mutex);
    return n;
}

/* ---------------------------------------------------- the hash rule -- */

/* apps_mutex held: is `path` in the apps' folder? The rest after it. */
static const char *inside(const char *path)
{
    size_t n = strlen(apps_dir);
    if (n == 0 || strncmp(path, apps_dir, n) != 0 || path[n] != '/')
        return NULL;
    return path + n + 1;
}

bool apps_in_place(const struct vfs_file *file)
{
    mutex_lock(&apps_mutex);
    bool yes = apps_fs != NULL && file->fs == apps_fs && inside(file->path) != NULL;
    mutex_unlock(&apps_mutex);
    return yes;
}

static void remember_refusal(const char *name, const char *why)
{
    strlcpy(refused_name, name, sizeof refused_name);
    strlcpy(refused_why, why, sizeof refused_why);
}

bool apps_refusal(const char *name, char *why, size_t why_size)
{
    mutex_lock(&apps_mutex);
    bool have = refused_name[0] != '\0' && strcmp(refused_name, name) == 0;
    if (have)
        strlcpy(why, refused_why, why_size);
    mutex_unlock(&apps_mutex);
    return have;
}

int apps_check_image(struct vfs_file *image, char *why, size_t why_size)
{
    char *root = kmalloc(FILE_PATH_MAX);
    if (root == NULL)
        return -ENOMEM;
    struct app_entry e;
    char name[APPS_NAME_MAX + 1] = "";
    char reason[288] = "";
    int err = 0;
    mutex_lock(&apps_mutex);
    const char *rest = apps_fs != NULL && image->fs == apps_fs ? inside(image->path) : NULL;
    const char *slash = rest != NULL ? strchr(rest, '/') : NULL;
    long at = -1;
    if (rest == NULL || slash == NULL || (size_t)(slash - rest) > APPS_NAME_MAX) {
        ksnprintf(reason, sizeof reason, "not an installed app's program");
        err = -EUNTRUSTED;
    } else {
        memcpy(name, rest, (size_t)(slash - rest));
        name[slash - rest] = '\0';
        at = find(table, table_count, name);
        if (at < 0) {
            ksnprintf(reason, sizeof reason, "%s is not on the list of installed apps%s", name,
                      list_damaged ? " (the list is damaged)" : "");
            err = -EUNTRUSTED;
        } else {
            e = table[at];
            if (strcmp(slash + 1, e.program) != 0) {
                ksnprintf(reason, sizeof reason, "only %s's program %s may run", name, e.program);
                err = -EUNTRUSTED;
            }
            if (err == 0 && path_join(root, FILE_PATH_MAX, "%s/%s", apps_dir, name) < 0) {
                ksnprintf(reason, sizeof reason, "%s's folder has too long a path", name);
                err = -EUNTRUSTED;
            }
        }
    }
    /* The same install, unchanged since a check said yes: yes (THE
     * VERDICT CACHE). */
    bool cached = err == 0 && cache_says_yes(&e, root, image);
    if (err == 0 && !cached)
        hashes_done++;
    mutex_unlock(&apps_mutex);
    if (err == 0 && !cached) {
        uint8_t digest[64];
        bool has_program;
        char detail[128] = "";
        struct walk walked = { .stamped = false };
        struct cred saved = cred_begin_system_work();
        int r = manifest_hash(root, e.program, image, false, digest, &has_program, detail,
                              sizeof detail, &walked, NULL);
        cred_end_system_work(saved);
        if (r < 0 || !has_program || memcmp(digest, e.hash, 64) != 0) {
            /* `detail` is only the first difference the walk met:
             * `apps check NAME` lists every one (apps_check_files). */
            ksnprintf(reason, sizeof reason, "%s has changed since it was installed%s%s: "
                      "install it again ('apps check %s' lists every change)", name,
                      detail[0] ? ": " : "", detail, name);
            err = -EUNTRUSTED;
        } else if (walked.stamped) {
            /* Kept only if every stamp still holds now, after the hash:
             * nothing changed while it was being read. */
            struct cached_app *fresh = cache_build(&walked, &e, image->fs);
            if (fresh != NULL) {
                mutex_lock(&apps_mutex);
                cache_keep(fresh, root, image);
                mutex_unlock(&apps_mutex);
            }
        }
        walk_free(&walked);
    }
    if (err < 0 && name[0] != '\0') {
        mutex_lock(&apps_mutex);
        remember_refusal(name, reason);
        mutex_unlock(&apps_mutex);
    }
    if (err < 0 && why != NULL)
        strlcpy(why, reason, why_size);
    kfree(root);
    return err;
}

int apps_network_of(const struct vfs_file *image, char *app_out, int *network_out)
{
    app_out[0] = '\0';
    /* Most programs are not apps' (every /bin program): no allocation for
     * them, only the look at where the file is. */
    if (!apps_in_place(image))
        return -ENOENT;
    char *path = kmalloc(FILE_PATH_MAX);
    if (path == NULL)
        return -ENOMEM;
    mutex_lock(&apps_mutex);
    const char *rest = apps_fs != NULL && image->fs == apps_fs ? inside(image->path) : NULL;
    const char *slash = rest != NULL ? strchr(rest, '/') : NULL;
    int err = 0;
    if (rest == NULL || slash == NULL || (size_t)(slash - rest) > APPS_NAME_MAX) {
        err = -ENOENT;                          /* not in an app's folder */
    } else {
        memcpy(app_out, rest, (size_t)(slash - rest));
        app_out[slash - rest] = '\0';
        if (!apps_name_ok(app_out) ||
            path_join(path, FILE_PATH_MAX, "%s/%s/%s", apps_dir, app_out,
                              APPS_CONF_FILE) < 0)
            err = -ENOENT;
    }
    mutex_unlock(&apps_mutex);
    if (err < 0) {
        app_out[0] = '\0';
        kfree(path);
        return err;
    }
    /* Read as the kernel (the folder is root's, the app.conf 0444) and
     * never through a link: the hash rule (apps_check_image) has just
     * found the folder as installed, app.conf included; only root could
     * change it since, and root can install anyway (THE HASH RULE). */
    char *text = kmalloc(APPS_CONF_MAX + 1);
    struct cred saved = cred_begin_system_work();
    struct vfs_file *file = NULL;
    long got = 0;
    if (text == NULL) {
        err = -ENOMEM;
    } else {
        err = vfs_open(path, FILE_READ | FILE_NOFOLLOW, &file);
        if (err == -ENOENT) {
            *network_out = APPS_NETWORK_UNDECLARED;     /* no app.conf: no line */
            err = 0;
            file = NULL;
            got = -1;
        }
    }
    if (err == 0 && file != NULL) {
        /* One byte more than allowed: a longer file is refused. */
        size_t have = 0;
        while (have <= APPS_CONF_MAX) {
            long n = vfs_read(file, text + have, APPS_CONF_MAX + 1 - have);
            if (n < 0) {
                err = (int)n;
                break;
            }
            if (n == 0)
                break;
            have += (size_t)n;
        }
        got = (long)have;
        vfs_close(file);
    }
    cred_end_system_work(saved);
    if (err == 0 && got >= 0) {
        int network = apps_conf_network(text, (size_t)got);
        if (network < 0)
            err = network;
        else
            *network_out = network;
    }
    kfree(text);
    kfree(path);
    return err;
}

bool apps_program_path(const char *name, char *out)
{
    if (!apps_name_ok(name))
        return false;
    mutex_lock(&apps_mutex);
    long at = apps_fs != NULL ? find(table, table_count, name) : -1;
    bool have = at >= 0 && path_join(out, FILE_PATH_MAX, "%s/%s/%s", apps_dir, name,
                                     table[at].program) == 0;
    mutex_unlock(&apps_mutex);
    return have;
}

/* ----------------------------------------------- installing, removing -- */

static void log_change(const char *format, const char *name)
{
    struct process *me = process_current();
    struct cred who = cred_current();
    security_event(SECURITY_EVENT_POLICY_CHANGED, who.uid, me ? process_pid(me) : 0,
                   me ? me->name : thread_current_name(), format, name);
}

int apps_begin(const char *name, char *staging_out)
{
    if (!apps_name_ok(name))
        return -EINVAL;
    const void *image;
    size_t size;
    if (program_find(name, &image, &size))
        return -EEXIST;                     /* a system program's name     */
    if (shell_name_reserved(name))
        return -EEXIST;                     /* one of kosh's own (K655)    */
    /* The kernel shell's commands too (run, format, service, ...): the
     * kernel shell runs its own command first, and in kosh an app named
     * `run` would take `run X` (security review K721). */
    for (size_t i = 0; i < shell_command_count(); i++)
        if (strcmp(shell_command_name(i), name) == 0)
            return -EEXIST;
    uint8_t random[8];
    random_bytes(random, sizeof random);
    char gen[APPS_GEN_DIGITS + 1];
    static const char digits[] = "0123456789abcdef";
    for (int i = 0; i < 8; i++) {
        gen[2 * i] = digits[random[i] >> 4];
        gen[2 * i + 1] = digits[random[i] & 15];
    }
    gen[APPS_GEN_DIGITS] = '\0';
    mutex_lock(&apps_mutex);
    int err = apps_fs == NULL ? -ENODEV : !store_is_ours() ? -ENODEV : 0;
    if (err == 0 && path_join(staging_out, FILE_PATH_MAX, "%s/.install-%s-%s", apps_dir,
                                      name, gen) < 0)
        err = -ENAMETOOLONG;
    if (err == 0) {
        struct cred saved = cred_begin_system_work();
        err = vfs_mkdir(staging_out);
        if (err == 0 && (err = vfs_chown(staging_out, UID_ROOT, GID_ROOT)) == 0)
            err = vfs_chmod(staging_out, 0700);
        cred_end_system_work(saved);
    }
    mutex_unlock(&apps_mutex);
    return err;
}

/* apps_mutex held: is `staging` a folder apps_begin made for some NAME?
 * Its NAME and GEN. */
static bool staging_ok(const char *staging, char *name, char *gen)
{
    const char *rest = inside(staging);
    if (rest == NULL || strchr(rest, '/') != NULL || !split_hidden(rest, ".install-", name, gen))
        return false;
    struct file_info info;
    return vfs_lstat(staging, &info) == 0 && info.type == FILE_TYPE_DIR;
}

int apps_commit(const char *name, const char *staging, const char *program)
{
    if (!apps_name_ok(name) || !apps_program_ok(program))
        return -EINVAL;
    char staged_name[APPS_NAME_MAX + 1], gen[APPS_GEN_DIGITS + 1];
    mutex_lock(&apps_mutex);
    struct filesystem *fs = apps_fs;
    if (fs == NULL || !store_is_ours()) {
        mutex_unlock(&apps_mutex);
        return -ENODEV;
    }
    struct cred saved = cred_begin_system_work();
    /* (Only a folder apps_begin made for this NAME is ever deleted.) */
    bool staged = staging_ok(staging, staged_name, gen) && strcmp(staged_name, name) == 0;
    mutex_unlock(&apps_mutex);
    /*
     * The hash - the whole app read, every file made root's, synced - runs
     * WITHOUT the lock (G8 item 7, measured with session.tree: a 16 MiB
     * install held it 283 ms on QEMU, and an app may be 512 MiB; every
     * app starting meanwhile waited for it in apps_check_image). The
     * staging folder is root's alone (0700, made by apps_begin for this
     * NAME), so only the installer writes there; and whatever changes in
     * it after the hash makes the program fail its check when it starts
     * (the list holds this hash). A commit or abort of the same folder
     * meanwhile is seen below: it is no longer staged, and this one fails.
     */
    int err = staged ? 0 : -EINVAL;
    uint8_t digest[64];
    bool has_program = false;
    char why[128] = "";
    struct text record = { NULL, 0, 0, false };
    if (err == 0)
        err = manifest_hash(staging, program, NULL, true, digest, &has_program, why, sizeof why,
                            NULL, &record);
    if (err == 0 && !has_program) {
        ksnprintf(why, sizeof why, "its program %s is not there", program);
        err = -ENOENT;
    }
    if (err == 0)
        err = vfs_sync_path(staging);
    mutex_lock(&apps_mutex);
    /* Still the same place for apps, still staged for this NAME? */
    if (apps_fs != fs || !store_is_ours()) {
        err = err == 0 ? -ENODEV : err;
        staged = false;                 /* (not this place's to delete now) */
    } else if (staged) {
        char again[APPS_NAME_MAX + 1], gen_again[APPS_GEN_DIGITS + 1];
        staged = staging_ok(staging, again, gen_again) && strcmp(again, name) == 0 &&
                 strcmp(gen_again, gen) == 0;
        if (!staged && err == 0)
            err = -EINVAL;              /* committed or aborted meanwhile */
    }
    cache_drop(name);                   /* an update: hashed again */
    struct app_entry *next = err == 0 ? kmalloc(sizeof table) : NULL;
    size_t count = table_count;
    if (err == 0 && next == NULL)
        err = -ENOMEM;
    if (err == 0) {
        memcpy(next, table, table_count * sizeof table[0]);
        long at = find(next, count, name);
        if (at < 0 && count == APPS_MAX)
            err = -ENOSPC;
        if (at < 0)
            at = (long)count++;
        if (err == 0) {
            struct app_entry *e = &next[at];
            memset(e, 0, sizeof *e);
            strlcpy(e->name, name, sizeof e->name);
            strlcpy(e->gen, gen, sizeof e->gen);
            strlcpy(e->program, program, sizeof e->program);
            memcpy(e->hash, digest, 64);
        }
    }
    if (err == 0 && cut_point == 1) {
        err = -EINTR;                       /* (a power cut, for the tests) */
        goto out;
    }
    if (err == 0)
        err = save_list(next, count);
    if (err == 0) {
        memcpy(table, next, count * sizeof table[0]);
        table_count = count;
        list_damaged = false;
        if (strcmp(refused_name, name) == 0)
            refused_name[0] = '\0';
        /* The manifest just put on the list, kept for `apps check`. Not
         * having it never stops the install (THE RECORD). */
        int kept = record.failed ? -ENOMEM : keep_record(name, record.data, record.length);
        if (kept < 0)
            klog_warn("Apps: %s: the record of its files was not kept (%s): 'apps check' "
                      "can't name what changes in it", name, error_name(kept));
        if (cut_point == 2) {
            err = -EINTR;
            goto out;
        }
        err = finish_install(name, gen);
        if (err < 0)
            klog_fail("Apps: %s is installed, but its folder could not be put in place (%s): "
                      "it is finished at the next start", name, error_name(err));
    } else {
        if (why[0] != '\0')
            klog_warn("Apps: %s not installed: %s", name, why);
        if (staged)
            delete_tree(staging);
    }
out:
    cred_end_system_work(saved);
    mutex_unlock(&apps_mutex);
    kfree(next);
    kfree(record.data);
    if (err == 0) {
        char hex[129];
        hex64(digest, hex);
        klog_ok("Apps: %s installed (%s, manifest %.16s...)", name, program, hex);
        log_change("installed the app %s", name);
    }
    return err;
}

int apps_abort(const char *staging)
{
    char name[APPS_NAME_MAX + 1], gen[APPS_GEN_DIGITS + 1];
    mutex_lock(&apps_mutex);
    struct cred saved = cred_begin_system_work();
    int err = apps_fs == NULL ? -ENODEV : staging_ok(staging, name, gen) ? 0 : -EINVAL;
    if (err == 0)
        err = delete_tree(staging);
    cred_end_system_work(saved);
    mutex_unlock(&apps_mutex);
    return err;
}

int apps_remove(const char *name)
{
    if (!apps_name_ok(name))
        return -EINVAL;
    char *app = kmalloc(FILE_PATH_MAX), *aside = kmalloc(FILE_PATH_MAX);
    struct app_entry *next = kmalloc(sizeof table);
    if (app == NULL || aside == NULL || next == NULL) {
        kfree(app);
        kfree(aside);
        kfree(next);
        return -ENOMEM;
    }
    mutex_lock(&apps_mutex);
    cache_drop(name);
    struct cred saved = cred_begin_system_work();
    int err = apps_fs == NULL || !store_is_ours() ? -ENODEV : 0;
    long at = err == 0 ? find(table, table_count, name) : -1;
    if (err == 0)
        err = join(app, apps_dir, name);
    bool folder = err == 0 && exists(app);
    if (err == 0 && at < 0 && !folder)
        err = -ENOENT;
    if (err == 0 && folder) {
        /* GEN of the install (or a new one for a folder not on the list). */
        char gen[APPS_GEN_DIGITS + 1] = "0000000000000000";
        if (at >= 0)
            strlcpy(gen, table[at].gen, sizeof gen);
        if (path_join(aside, FILE_PATH_MAX, "%s/.remove-%s-%s", apps_dir, name, gen) < 0)
            err = -ENAMETOOLONG;
        if (err == 0 && exists(aside))
            delete_tree(aside);
        if (err == 0)
            err = vfs_rename(app, aside);
    }
    if (err == 0 && at >= 0) {
        size_t count = 0;
        for (size_t i = 0; i < table_count; i++)
            if ((long)i != at)
                next[count++] = table[i];
        err = save_list(next, count);
        if (err == 0) {
            memcpy(table, next, count * sizeof table[0]);
            table_count = count;
        } else if (folder) {
            vfs_rename(aside, app);         /* not saved: not done either */
        }
    }
    if (err == 0 && folder)
        delete_tree(aside);
    if (err == 0) {
        drop_record(name);
        vfs_sync_path(apps_dir);
    }
    cred_end_system_work(saved);
    mutex_unlock(&apps_mutex);
    kfree(app);
    kfree(aside);
    kfree(next);
    if (err == 0) {
        klog_ok("Apps: %s uninstalled", name);
        log_change("uninstalled the app %s", name);
    }
    return err;
}

long apps_list(struct security_app *out, size_t max)
{
    mutex_lock(&apps_mutex);
    long total = apps_fs == NULL ? -ENODEV : (long)table_count;
    for (size_t i = 0; total > 0 && i < table_count && i < max; i++) {
        memset(&out[i], 0, sizeof out[i]);
        strlcpy(out[i].name, table[i].name, sizeof out[i].name);
        strlcpy(out[i].gen, table[i].gen, sizeof out[i].gen);
        strlcpy(out[i].program, table[i].program, sizeof out[i].program);
        /* (Too long a path - never with APPS_PATH and a valid name -
         * shows as an empty one, never a cut one.) */
        path_join(out[i].path, sizeof out[i].path, "%s/%s", apps_dir, table[i].name);
    }
    mutex_unlock(&apps_mutex);
    return total;
}

/* ------------------------------------------- apps check: every change -- */

/*
 * apps_check_files (SECURITY_APP_CHECK, `apps check NAME`; debt K226):
 * the app's folder as it is now against its record (THE RECORD, above),
 * every difference a line. The folder is read leniently: where the hash
 * rule stops at the first thing it can't accept, this goes on and names
 * each one, by the same rules (walk_dir's) - a link or special file, a
 * file or folder that is not root's and read-only, a second name (hard
 * link), a name that can't be in an app, folders too deep, a file that
 * can't be read. Then files and folders are compared with the record by
 * path: changed (other bytes or another size, or a folder where a file
 * was), missing, added. As the kernel: the folder may have been made
 * unreadable. Nothing is changed, and no verdict is cached.
 */

/* One file or folder found in the app's folder now. */
struct found {
    char    *path;                  /* relative to the app's folder          */
    char     kind;                  /* 'd', 'f', or 'x' (a link, a device)   */
    bool     not_root, linked, deep, unreadable;
    uint64_t size;
    uint8_t  digest[64];            /* 'f': of its bytes now                 */
};

struct scan {
    const char   *root;
    struct found *items;
    size_t        count, capacity;
    uint64_t      bytes;
    bool          bad_names;        /* names no manifest can hold were met  */
    char         *out;              /* the lines (NUL-terminated)           */
    size_t        size, used;
    bool          full;             /* a line didn't fit: no more are added */
    long          lines;
};

/* One line "KIND<TAB>PATH\n" of the answer: counted even when it doesn't
 * fit, and the text keeps only whole lines. */
static void scan_say(struct scan *s, const char *kind, const char *path)
{
    s->lines++;
    size_t need = strlen(kind) + 1 + strlen(path) + 1;
    if (s->full || s->used + need + 1 > s->size) {
        s->full = true;
        return;
    }
    ksnprintf(s->out + s->used, s->size - s->used, "%s\t%s\n", kind, path);
    s->used += need;
}

static int scan_add(struct scan *s, const char *rel, char kind, uint64_t size)
{
    if (s->count == APPS_FILES_MAX)
        return -EFBIG;
    if (s->count == s->capacity) {
        size_t capacity = s->capacity ? s->capacity * 2 : 32;
        struct found *bigger = kmalloc(capacity * sizeof *bigger);
        if (bigger == NULL)
            return -ENOMEM;
        if (s->count > 0)
            memcpy(bigger, s->items, s->count * sizeof *bigger);
        kfree(s->items);
        s->items = bigger;
        s->capacity = capacity;
    }
    size_t n = strlen(rel) + 1;
    char *copy = kmalloc(n);
    if (copy == NULL)
        return -ENOMEM;
    memcpy(copy, rel, n);
    struct found *f = &s->items[s->count++];
    memset(f, 0, sizeof *f);
    f->path = copy;
    f->kind = kind;
    f->size = size;
    return 0;
}

/* Everything below s->root/rel ("" for the folder itself). */
static int scan_dir(struct scan *s, const char *rel, int depth)
{
    char *dir_path = kmalloc(FILE_PATH_MAX);
    char *child_rel = kmalloc(FILE_PATH_MAX);
    char *child_abs = kmalloc(FILE_PATH_MAX);
    struct file_entry *entry = kmalloc(sizeof *entry);
    struct vfs_file *dir = NULL;
    int err = dir_path && child_rel && child_abs && entry ? 0 : -ENOMEM;
    if (err == 0)
        err = rel[0] ? join(dir_path, s->root, rel)
                     : (strlcpy(dir_path, s->root, FILE_PATH_MAX), 0);
    if (err == 0)
        err = vfs_open(dir_path, FILE_READ | FILE_DIRECTORY | FILE_NOFOLLOW, &dir);
    while (err == 0) {
        int r = vfs_readdir(dir, entry);
        if (r <= 0) {
            err = r;
            break;
        }
        size_t length = strlen(entry->name);
        int made = -EINVAL;
        if (apps_part_ok(entry->name, length))
            made = rel[0] ? path_join(child_rel, APPS_ENTRY_PATH_MAX + 1, "%s/%s", rel,
                                      entry->name)
                          : path_join(child_rel, APPS_ENTRY_PATH_MAX + 1, "%s", entry->name);
        if (made < 0 || join(child_abs, s->root, child_rel) < 0) {
            /* Not a name a manifest can hold: said with its folder. */
            s->bad_names = true;
            scan_say(s, "badname", rel[0] ? rel : ".");
            continue;
        }
        struct file_info info;
        if ((err = vfs_lstat(child_abs, &info)) < 0)
            break;
        bool folder = info.type == FILE_TYPE_DIR;
        char kind = folder ? 'd' : info.type == FILE_TYPE_FILE ? 'f' : 'x';
        if ((err = scan_add(s, child_rel, kind, kind == 'f' ? info.size : 0)) < 0)
            break;
        struct found *f = &s->items[s->count - 1];
        f->not_root = kind != 'x' && (info.uid != UID_ROOT || (info.mode & 022) != 0);
        f->linked = kind == 'f' && info.links > 1;
        if (kind == 'f') {
            s->bytes += info.size;
            if (s->bytes > APPS_BYTES_MAX) {
                err = -EFBIG;
                break;
            }
        }
        if (folder && depth + 1 >= APPS_DEPTH_MAX)
            f->deep = true;             /* (the hash rule refuses it there) */
        else if (folder && (err = scan_dir(s, child_rel, depth + 1)) < 0)
            break;
    }
    if (dir != NULL)
        vfs_close(dir);
    kfree(dir_path);
    kfree(child_rel);
    kfree(child_abs);
    kfree(entry);
    return err;
}

/* By path, in byte order (as the manifest): sort_items' shell sort. */
static void sort_found(struct found *items, size_t n)
{
    static const size_t gaps[] = { 701, 301, 132, 57, 23, 10, 4, 1 };
    for (size_t g = 0; g < sizeof gaps / sizeof gaps[0]; g++) {
        size_t gap = gaps[g];
        for (size_t i = gap; i < n; i++) {
            struct found t = items[i];
            size_t j = i;
            for (; j >= gap && strcmp(items[j - gap].path, t.path) > 0; j -= gap)
                items[j] = items[j - gap];
            items[j] = t;
        }
    }
}

/* One line of a record: 'd' or 'f', its path (`path_n` bytes, not
 * terminated), and a file's size and hash (APPS_HASH_HEX digits). False
 * at the end, or at a line that is not one (a record whose hash is the
 * list's never has one). */
struct record_line {
    char        kind;
    const char *path, *hex;
    size_t      path_n;
    uint64_t    size;
};

static bool record_next(const char **at, const char *end, struct record_line *out)
{
    const char *p = *at;
    const char *eol = p;
    while (eol < end && *eol != '\n')
        eol++;
    if (eol >= end || eol - p < 3 || p[1] != '\t')
        return false;
    *at = eol + 1;
    out->kind = p[0];
    if (p[0] == 'd') {
        out->path = p + 2;
        out->path_n = (size_t)(eol - p - 2);
        return true;
    }
    if (p[0] != 'f')
        return false;
    const char *q = p + 2;
    uint64_t size = 0;
    while (q < eol && *q >= '0' && *q <= '9')
        size = size * 10 + (uint64_t)(*q++ - '0');
    if (eol - q < 1 + APPS_HASH_HEX + 2 || q[0] != '\t' || q[1 + APPS_HASH_HEX] != '\t')
        return false;
    out->size = size;
    out->hex = q + 1;
    out->path = q + 2 + APPS_HASH_HEX;
    out->path_n = (size_t)(eol - out->path);
    return true;
}

/* A found path against a record's, in byte order. */
static int path_compare(const char *a, const char *b, size_t b_n)
{
    size_t a_n = strlen(a);
    int c = memcmp(a, b, a_n < b_n ? a_n : b_n);
    if (c != 0)
        return c;
    return a_n < b_n ? -1 : a_n > b_n ? 1 : 0;
}

/* What is wrong with a found item whatever the record says. */
static void scan_say_problems(struct scan *s, const struct found *f)
{
    if (f->kind == 'x')
        scan_say(s, "link", f->path);
    if (f->not_root)
        scan_say(s, "owner", f->path);
    if (f->linked)
        scan_say(s, "hardlink", f->path);
    if (f->deep)
        scan_say(s, "deep", f->path);
    if (f->unreadable)
        scan_say(s, "unreadable", f->path);
}

/* The record against what was found: every path of either, once. */
static void compare_record(struct scan *s, const char *text, size_t length, char *path)
{
    const char *at = text + sizeof APPS_MANIFEST_HEADER;    /* past "...1\n" */
    const char *end = text + length;
    struct record_line r;
    bool more = record_next(&at, end, &r);
    size_t i = 0;
    while (i < s->count || more) {
        const struct found *f = i < s->count ? &s->items[i] : NULL;
        int c = f == NULL ? 1 : !more ? -1 : path_compare(f->path, r.path, r.path_n);
        if (c > 0) {
            size_t n = r.path_n < FILE_PATH_MAX - 1 ? r.path_n : FILE_PATH_MAX - 1;
            memcpy(path, r.path, n);
            path[n] = '\0';
            scan_say(s, "missing", path);
            more = record_next(&at, end, &r);
            continue;
        }
        if (c < 0) {
            if (f->kind != 'x')         /* (a link: said as one, below) */
                scan_say(s, "added", f->path);
        } else {
            bool changed = f->kind != 'x' && f->kind != r.kind;
            if (!changed && f->kind == 'f' && !f->unreadable) {
                char hex[129];
                hex64(f->digest, hex);
                changed = f->size != r.size || memcmp(hex, r.hex, APPS_HASH_HEX) != 0;
            }
            if (changed)
                scan_say(s, "changed", f->path);
            more = record_next(&at, end, &r);
        }
        scan_say_problems(s, f);
        i++;
    }
}

long apps_check_files(const char *name, char *out, size_t size)
{
    if (!apps_name_ok(name))
        return -EINVAL;
    char *root = kmalloc(FILE_PATH_MAX), *record_at = kmalloc(FILE_PATH_MAX);
    char *path = kmalloc(FILE_PATH_MAX), *line = kmalloc(FILE_PATH_MAX + 200);
    if (root == NULL || record_at == NULL || path == NULL || line == NULL) {
        kfree(root);
        kfree(record_at);
        kfree(path);
        kfree(line);
        return -ENOMEM;
    }
    struct app_entry e;
    memset(&e, 0, sizeof e);
    mutex_lock(&apps_mutex);
    long at = apps_fs != NULL ? find(table, table_count, name) : -1;
    int err = apps_fs == NULL ? -ENODEV : at < 0 ? -ENOENT : 0;
    if (err == 0) {
        e = table[at];
        err = join(root, apps_dir, name);
        if (err == 0)
            err = record_path(record_at, name, "");
    }
    mutex_unlock(&apps_mutex);

    struct scan s = { .root = root, .out = out, .size = size };
    if (size > 0)
        out[0] = '\0';
    struct cred saved = cred_begin_system_work();
    bool folder = false;
    if (err == 0) {
        struct file_info info;
        int r = vfs_lstat(root, &info);
        if (r == 0 && info.type == FILE_TYPE_DIR) {
            folder = true;
            if (info.uid != UID_ROOT || (info.mode & 022) != 0)
                scan_say(&s, "owner", ".");
        } else if (r == 0) {
            scan_say(&s, "link", ".");      /* not a folder at all */
        } else if (r == -ENOENT) {
            scan_say(&s, "missing", ".");
        } else {
            err = r;
        }
    }
    if (err == 0 && folder)
        err = scan_dir(&s, "", 0);
    if (err == 0)
        sort_found(s.items, s.count);

    /* Every file's bytes now, and the manifest they make - the list's
     * own, when nothing a manifest can't hold is there. */
    bool clean = folder && !s.bad_names;
    struct blake2b now;
    blake2b_init(&now);
    blake2b_update(&now, APPS_MANIFEST_HEADER "\n", sizeof APPS_MANIFEST_HEADER);
    for (size_t i = 0; err == 0 && i < s.count; i++) {
        struct found *f = &s.items[i];
        size_t n = 0;
        if (f->kind == 'd') {
            n = (size_t)ksnprintf(line, FILE_PATH_MAX + 200, "d\t%s\n", f->path);
        } else if (f->kind == 'f') {
            struct vfs_file *file = NULL;
            struct file_info info;
            int r = join(path, root, f->path);
            if (r == 0)
                r = vfs_open(path, FILE_READ | FILE_NOFOLLOW, &file);
            if (r == 0) {
                r = vfs_fstat(file, &info);
                if (r == 0) {
                    f->size = info.size;
                    r = hash_open_file(file, info.size, f->digest);
                }
                vfs_close(file);
            }
            if (r == -ENOMEM) {
                err = r;
                break;
            }
            f->unreadable = r < 0;
            clean = clean && r == 0;
            char hex[129];
            hex64(f->digest, hex);
            n = (size_t)ksnprintf(line, FILE_PATH_MAX + 200, "f\t%lu\t%s\t%s\n", f->size, hex,
                                  f->path);
        } else {
            clean = false;
        }
        blake2b_update(&now, line, n);
    }
    uint8_t digest[64];
    blake2b_final(&now, digest);
    bool same = err == 0 && clean && memcmp(digest, e.hash, 64) == 0;

    /* The record - used only if it is the very manifest on the list. */
    void *data = NULL;
    size_t length = 0;
    bool have_record = false;
    if (err == 0 && vfs_read_whole(record_at, 4u << 20, &data, &length) == 0) {
        struct blake2b b;
        uint8_t kept[64];
        blake2b_init(&b);
        blake2b_update(&b, data, length);
        blake2b_final(&b, kept);
        have_record = memcmp(kept, e.hash, 64) == 0 && length >= sizeof APPS_MANIFEST_HEADER &&
                      memcmp(data, APPS_MANIFEST_HEADER "\n", sizeof APPS_MANIFEST_HEADER) == 0;
    }
    cred_end_system_work(saved);

    if (err == 0 && have_record) {
        compare_record(&s, data, length, path);
    } else if (err == 0) {
        for (size_t i = 0; i < s.count; i++)
            scan_say_problems(&s, &s.items[i]);
        /* Without its record only "the same or not" can be told (of a
         * folder that is there: one that isn't was said above). */
        if (!same && folder)
            scan_say(&s, "unknown", ".");
    }
    long lines = err == 0 ? s.lines : err;

    kfree(data);
    for (size_t i = 0; i < s.count; i++)
        kfree(s.items[i].path);
    kfree(s.items);
    kfree(root);
    kfree(record_at);
    kfree(path);
    kfree(line);
    return lines;
}
