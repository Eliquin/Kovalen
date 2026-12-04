/*
 * config_folder.c - what /config shows, and moving it. See config_folder.h.
 *
 * STATE (under config_lock)
 *   ram       the RAM filesystem mounted at /config, or NULL
 *   on_disk   the filesystem /config is bound to, or NULL
 * At most one of them is set; after config_folder_init() exactly one is,
 * except when memory ran out (then /config is missing and the settings
 * library reports that programs can't save - nothing crashes).
 *
 * Settings folders are flat: a file per program. Moving copies those files
 * (subfolders, which the library never makes, are left behind) and skips
 * files over MAX_FILE: settings files are a few hundred bytes.
 */
#include "fs/config_folder.h"
#include "fs/vfs.h"
#include "proc/cred.h"
#include "sync/mutex.h"
#include "mm/kheap.h"
#include "lib/string.h"
#include "lib/errno.h"
#include "lib/format.h"
#include "lib/kprintf.h"
#include "lib/klog.h"

#define MAX_FILE   (256u * 1024)        /* bigger isn't a settings file */
#define MAX_FILES  128                  /* moved at most               */

static struct mutex config_lock = MUTEX_INIT(config_lock, "/config");
static bool ready;                      /* config_folder_init() ran       */
static struct filesystem *ram;
static struct filesystem *on_disk;
static char disk_folder[FILE_PATH_MAX]; /* "/disk/LearnOS/Config"          */

/* ------------------------------------------------------------ copying -- */

/* A file in memory, between two folders. */
struct held_file {
    struct held_file *next;
    size_t            size;
    char              name[FILE_NAME_MAX];
    uint8_t          *data;
};

static void free_held(struct held_file *list)
{
    while (list != NULL) {
        struct held_file *next = list->next;
        kfree(list->data);
        kfree(list);
        list = next;
    }
}

/* Read the files of folder `from` into memory. Returns how many (the
 * list can be shorter than the folder: a file that can't be read is
 * logged and skipped - losing one setting beats losing all). */
static size_t hold_files(const char *from, struct held_file **list_out)
{
    *list_out = NULL;
    struct vfs_file *dir;
    if (vfs_open(from, FILE_READ | FILE_DIRECTORY, &dir) < 0)
        return 0;
    size_t count = 0;
    struct file_entry entry;
    while (count < MAX_FILES && vfs_readdir(dir, &entry) == 1) {
        if (entry.type != FILE_TYPE_FILE)
            continue;
        if (entry.size > MAX_FILE) {
            klog_warn("Settings: %s/%s is too big to be a settings file; not moved", from,
                      entry.name);
            continue;
        }
        char path[FILE_PATH_MAX];
        struct held_file *h = kzalloc(sizeof *h);
        int err = h == NULL ? -ENOMEM : 0;
        if (err == 0 && (size_t)ksnprintf(path, sizeof path, "%s/%s", from, entry.name) >= sizeof path)
            err = -ENAMETOOLONG;
        void *data = NULL;
        if (err == 0)
            err = vfs_read_whole(path, MAX_FILE, &data, &h->size);
        if (err < 0) {
            klog_warn("Settings: can't read %s/%s (%s); not moved", from, entry.name,
                      error_name(err));
            kfree(h);
            continue;
        }
        h->data = data;
        strlcpy(h->name, entry.name, sizeof h->name);
        h->next = *list_out;
        *list_out = h;
        count++;
    }
    vfs_close(dir);
    return count;
}

/* Write held files into folder `to`. Existing files are kept unless
 * `overwrite`. Returns how many were written.
 *
 * The settings are the USER's: the files are made as `user`, whoever
 * moves them (usually root's disk thread, at a mount or unmount) - or the
 * desktop could read its settings in the RAM /config but not save them.
 * On a FAT disk owners don't exist and this changes nothing. A program's
 * thread can't switch credentials; one that gets here (a user's umount)
 * already acts as the user. */
static size_t place_files(const struct held_file *list, const char *to, bool overwrite)
{
    size_t written = 0;
    bool switched = cred_can_switch();
    struct cred old = switched ? cred_set_current(CRED_USER) : CRED_ROOT;
    for (const struct held_file *h = list; h != NULL; h = h->next) {
        char path[FILE_PATH_MAX];
        if ((size_t)ksnprintf(path, sizeof path, "%s/%s", to, h->name) >= sizeof path)
            continue;
        struct file_info info;
        if (!overwrite && vfs_stat(path, &info) == 0)
            continue;                   /* the copy already there wins */
        struct vfs_file *file;
        int err = vfs_open(path, FILE_WRITE | FILE_CREATE | FILE_TRUNCATE, &file);
        if (err == 0) {
            long n = h->size ? vfs_write(file, h->data, h->size) : 0;
            if (n < 0)
                err = (int)n;
            else if ((size_t)n != h->size)
                err = -ENOSPC;
            vfs_close(file);
        }
        if (err < 0) {
            klog_warn("Settings: can't write %s (%s)", path, error_name(err));
            vfs_unlink(path);           /* no half file */
            continue;
        }
        written++;
    }
    if (switched)
        cred_set_current(old);
    return written;
}

/* ------------------------------------------------------------ helpers -- */

/* The first FAT32 volume mounted at /disk, /disk1, ... that can be
 * written. Its mount path goes to `path_out`. */
static struct filesystem *find_disk(char *path_out)
{
    char path[FILE_PATH_MAX];
    struct filesystem *fs;
    for (size_t i = 0; vfs_mount_at_index(i, path, &fs); i++) {
        bool disk_path = strncmp(path, "/disk", 5) == 0 && strchr(path + 1, '/') == NULL;
        if (disk_path && !fs->read_only && strcmp(fs->type, "fat32") == 0) {
            strlcpy(path_out, path, FILE_PATH_MAX);
            return fs;
        }
    }
    return NULL;
}

/* Make directory `path` unless it is one already. */
static int ensure_dir(const char *path)
{
    struct file_info info;
    int err = vfs_stat(path, &info);
    if (err == 0)
        return info.type == FILE_TYPE_DIR ? 0 : -ENOTDIR;
    if (err != -ENOENT)
        return err;
    err = vfs_mkdir(path);
    return err == -EEXIST ? 0 : err;
}

/* Mount a fresh RAM filesystem at /config (lock held, nothing there). */
static int mount_ram(void)
{
    /* The user's settings: the folder belongs to them (proc/cred.h). */
    struct filesystem *fs = ramfs_create(UID_USER, GID_USERS, 0755);
    if (fs == NULL)
        return -ENOMEM;
    int err = vfs_mount(CONFIG_PATH, fs);
    if (err < 0) {
        mutex_lock(&fs->lock);
        fs->ops->unmount(fs);
        mutex_unlock(&fs->lock);
        kfree(fs);
        return err;
    }
    ram = fs;
    return 0;
}

/* ------------------------------------------------------------- moving -- */

/* Lock held. Put /config on a disk if there is one, else in RAM. */
static void attach_locked(void)
{
    if (!ready || on_disk != NULL)
        return;
    char mount_path[FILE_PATH_MAX], folder[FILE_PATH_MAX], parent[FILE_PATH_MAX];
    struct filesystem *disk = find_disk(mount_path);
    int err = disk == NULL ? -ENOENT : 0;
    if (err == 0 &&
        ((size_t)ksnprintf(folder, sizeof folder, "%s/" CONFIG_DISK_FOLDER, mount_path) >= sizeof folder ||
         (size_t)ksnprintf(parent, sizeof parent, "%s/LearnOS", mount_path) >= sizeof parent))
        err = -ENAMETOOLONG;
    if (err == 0)
        err = ensure_dir(parent);
    if (err == 0)
        err = ensure_dir(folder);
    if (err < 0 && disk != NULL)
        klog_warn("Settings: can't make %s (%s); keeping them in memory", folder,
                  error_name(err));

    if (err == 0 && ram != NULL) {
        /* Settings made in RAM so far go along (unless the disk has its
         * own copy: what is on the disk is what the user saved). */
        struct held_file *held;
        hold_files(CONFIG_PATH, &held);
        err = vfs_unmount(CONFIG_PATH);
        if (err < 0) {
            free_held(held);
            klog_warn("Settings: /config is in use; it stays in memory for now");
            return;
        }
        ram = NULL;
        size_t moved = place_files(held, folder, false);
        free_held(held);
        if (moved > 0)
            klog_info("Settings: %lu file(s) made in memory moved to %s", (uint64_t)moved,
                      folder);
    }
    if (err == 0) {
        err = ensure_dir(CONFIG_PATH);
        if (err == 0)
            err = vfs_bind(CONFIG_PATH, folder);
        if (err == 0) {
            on_disk = disk;
            strlcpy(disk_folder, folder, sizeof disk_folder);
            klog_ok("Settings: /config is %s, kept on the disk", folder);
            return;
        }
        klog_warn("Settings: can't show %s as /config (%s)", folder, error_name(err));
    }
    if (ram == NULL) {
        err = ensure_dir(CONFIG_PATH);
        if (err == 0)
            err = mount_ram();
        if (err == 0)
            klog_info("Settings: no FAT32 disk to keep them on: /config is in memory "
                      "until shutdown (see `format`, `mount`)");
        else
            klog_fail("Settings: no /config at all (%s); programs can't save settings",
                      error_name(err));
    }
}

void config_folder_init(void)
{
    mutex_lock(&config_lock);
    ready = true;
    attach_locked();
    mutex_unlock(&config_lock);
}

void config_folder_attach(void)
{
    mutex_lock(&config_lock);
    attach_locked();
    mutex_unlock(&config_lock);
}

int config_folder_detach(struct filesystem *fs)
{
    mutex_lock(&config_lock);
    if (on_disk == NULL || on_disk != fs) {
        mutex_unlock(&config_lock);
        return 0;
    }
    /* Take the settings out first: after the unbind the disk is no
     * longer reachable through /config. */
    struct held_file *held;
    hold_files(CONFIG_PATH, &held);
    int err = vfs_unmount(CONFIG_PATH);         /* the bind only */
    if (err < 0) {
        free_held(held);
        mutex_unlock(&config_lock);
        return err;
    }
    on_disk = NULL;
    disk_folder[0] = '\0';
    err = mount_ram();
    if (err == 0) {
        place_files(held, CONFIG_PATH, true);
        klog_info("Settings: the disk is leaving; /config is in memory now");
    } else {
        klog_fail("Settings: no /config while the disk is away (%s)", error_name(err));
    }
    free_held(held);
    mutex_unlock(&config_lock);
    return 0;
}

bool config_folder_where(char *out, size_t size)
{
    mutex_lock(&config_lock);
    bool kept = on_disk != NULL;
    strlcpy(out, kept ? disk_folder : "", size);
    mutex_unlock(&config_lock);
    return kept;
}
