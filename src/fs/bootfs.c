/*
 * bootfs.c - files the bootloader loaded, as a read-only directory tree.
 *
 * Mounted at /bin for the programs and at /res for the resources: each
 * shows one boot FOLDER (proc/programs.h) and every folder below it. The
 * folder name is the filesystem's `data`. A module loaded from
 * /boot/res/defaults/desktop.conf has the folder "res/defaults", so in the
 * bootfs of "res" it is the file "defaults/desktop.conf": folders are not
 * stored anywhere, they exist because files are in them. Reading a file
 * reads the module's memory directly. Nothing can be changed. This is how
 * `run hello` finds /bin/hello, even on a computer without a disk.
 *
 * OPEN FILES
 * A file's `node` is its module number + 1. A directory's node is a small
 * allocated copy of its full folder name ("res/defaults"), freed at close.
 *
 * LISTING A DIRECTORY
 * The cookie walks the module list twice: first (cookie < N) looking for
 * subfolders - module i shows one if its folder is below this directory and
 * no earlier module showed the same one - then (N <= cookie < 2N) for the
 * directory's own files. No state is kept between calls, so a listing can
 * be resumed anywhere, as readdir requires.
 */
#include "fs/vfs.h"
#include "proc/cred.h"
#include "proc/programs.h"
#include "boot/boot_info.h"
#include "mm/kheap.h"
#include "lib/string.h"
#include "lib/errno.h"

#define FOLDER_MAX BOOT_MODULE_FOLDER_MAX

/* The boot folder a bootfs shows ("bin", "res"). */
static const char *folder_of(const struct filesystem *fs)
{
    return fs->data;
}

/* "res" + "defaults" -> "res/defaults" ("" adds nothing). -ENAMETOOLONG
 * if it can't be a boot folder at all. */
static int folder_join(const char *folder, const char *sub, size_t sub_length, char *out)
{
    size_t length = strlen(folder);
    if (sub_length == 0) {
        strlcpy(out, folder, FOLDER_MAX);
        return 0;
    }
    if (length + 1 + sub_length >= FOLDER_MAX)
        return -ENAMETOOLONG;
    memcpy(out, folder, length);
    out[length] = '/';
    memcpy(out + length + 1, sub, sub_length);
    out[length + 1 + sub_length] = '\0';
    return 0;
}

/* Is `folder` equal to `dir` (exact) or somewhere below it (below)? */
static bool is_below(const char *folder, const char *dir)
{
    size_t n = strlen(dir);
    return strncmp(folder, dir, n) == 0 && folder[n] == '/';
}

/* Does any module live in `dir` or below? Then the directory exists. */
static bool dir_exists(const char *dir)
{
    for (size_t i = 0; i < boot_module_total(); i++) {
        const char *folder = boot_module_folder(i);
        if (strcmp(folder, dir) == 0 || is_below(folder, dir))
            return true;
    }
    return false;
}

/* What `path` (relative to the bootfs root, normalised) names. */
enum found { FOUND_NOTHING, FOUND_FILE, FOUND_DIR };

static enum found find(const char *root, const char *path, size_t *index_out,
                       char *dir_out)
{
    if (*path == '\0') {
        strlcpy(dir_out, root, FOLDER_MAX);
        return FOUND_DIR;
    }
    const char *slash = strrchr(path, '/');
    const char *name = slash ? slash + 1 : path;
    char parent[FOLDER_MAX];
    if (folder_join(root, path, slash ? (size_t)(slash - path) : 0, parent) < 0)
        return FOUND_NOTHING;
    for (size_t i = 0; i < boot_module_total(); i++) {
        if (strcmp(boot_module_folder(i), parent) == 0 &&
            strcmp(boot_module_name(i), name) == 0) {
            *index_out = i;
            return FOUND_FILE;
        }
    }
    char dir[FOLDER_MAX];
    if (folder_join(root, path, strlen(path), dir) == 0 && dir_exists(dir)) {
        strlcpy(dir_out, dir, FOLDER_MAX);
        return FOUND_DIR;
    }
    return FOUND_NOTHING;
}

static bool is_dir(const struct vfs_file *file)
{
    return file->type == FILE_TYPE_DIR;
}

static int bootfs_open(struct filesystem *fs, const char *path, unsigned flags,
                       struct vfs_file *file)
{
    if (flags & (FILE_WRITE | FILE_CREATE | FILE_TRUNCATE | FILE_APPEND))
        return -EROFS;
    size_t index = 0;
    char dir[FOLDER_MAX];
    switch (find(folder_of(fs), path, &index, dir)) {
    case FOUND_FILE:
        file->node = (void *)(index + 1);
        file->type = FILE_TYPE_FILE;
        return 0;
    case FOUND_DIR: {
        char *copy = kmalloc(FOLDER_MAX);
        if (copy == NULL)
            return -ENOMEM;
        strlcpy(copy, dir, FOLDER_MAX);
        file->node = copy;
        file->type = FILE_TYPE_DIR;
        return 0;
    }
    case FOUND_NOTHING:
        break;
    }
    return -ENOENT;
}

static void bootfs_close(struct vfs_file *file)
{
    if (is_dir(file))
        kfree(file->node);
    file->node = NULL;
}

static size_t module_of(const struct vfs_file *file)
{
    return (size_t)file->node - 1;
}

static long bootfs_read(struct vfs_file *file, uint64_t offset, void *buffer, size_t size)
{
    if (is_dir(file))
        return -EISDIR;
    size_t total;
    const uint8_t *data = boot_module_data(module_of(file), &total);
    if (data == NULL || offset >= total)
        return 0;
    if (size > total - offset)
        size = (size_t)(total - offset);
    memcpy(buffer, data + offset, size);
    return (long)size;
}

static long bootfs_write(struct vfs_file *file, uint64_t offset, const void *buffer,
                         size_t size)
{
    (void)file; (void)offset; (void)buffer; (void)size;
    return -EROFS;
}

static int bootfs_truncate(struct vfs_file *file, uint64_t size)
{
    (void)file; (void)size;
    return -EROFS;
}

/*
 * Permissions: everything belongs to root and can't be changed (the boot
 * image is read-only). Programs (/bin) are r-x for everybody, other files
 * (/res) r--, folders r-x.
 */
#define MODE_PROGRAM 0555u
#define MODE_FILE    0444u
#define MODE_DIR     0555u

static void file_info_of(size_t index, struct file_info *out)
{
    size_t size;
    boot_module_data(index, &size);
    bool program = strcmp(boot_module_folder(index), BOOT_FOLDER_PROGRAMS) == 0;
    *out = (struct file_info){ .type = FILE_TYPE_FILE, .attributes = FILE_ATTR_READ_ONLY,
                               .size = size, .mode = program ? MODE_PROGRAM : MODE_FILE,
                               .uid = UID_ROOT, .gid = GID_ROOT };
}

static void dir_info(struct file_info *out)
{
    *out = (struct file_info){ .type = FILE_TYPE_DIR, .attributes = FILE_ATTR_READ_ONLY,
                               .mode = MODE_DIR, .uid = UID_ROOT, .gid = GID_ROOT };
}

/* The name of the folder directly below `dir` that `folder` is in:
 * ("res/defaults/x", "res") -> "defaults". */
static void child_name(const char *folder, const char *dir, char *out, size_t size)
{
    const char *start = folder + strlen(dir) + 1;
    const char *end = strchr(start, '/');
    size_t length = end ? (size_t)(end - start) : strlen(start);
    if (length >= size)
        length = size - 1;
    memcpy(out, start, length);
    out[length] = '\0';
}

/* Did a module before `index` already show the subfolder `name` of `dir`? */
static bool shown_before(size_t index, const char *dir, const char *name)
{
    for (size_t j = 0; j < index; j++) {
        const char *folder = boot_module_folder(j);
        if (!is_below(folder, dir))
            continue;
        char other[FILE_NAME_MAX];
        child_name(folder, dir, other, sizeof other);
        if (strcmp(other, name) == 0)
            return true;
    }
    return false;
}

static int bootfs_readdir(struct vfs_file *file, uint64_t *cookie, struct file_entry *out)
{
    if (!is_dir(file))
        return -ENOTDIR;
    const char *dir = file->node;
    size_t total = boot_module_total();
    /* First the subfolders. */
    for (; *cookie < total; (*cookie)++) {
        size_t i = (size_t)*cookie;
        const char *folder = boot_module_folder(i);
        if (!is_below(folder, dir))
            continue;
        char name[FILE_NAME_MAX];
        child_name(folder, dir, name, sizeof name);
        if (shown_before(i, dir, name))
            continue;
        memset(out, 0, sizeof *out);
        strlcpy(out->name, name, sizeof out->name);
        out->type = FILE_TYPE_DIR;
        out->attributes = FILE_ATTR_READ_ONLY;
        out->mode = MODE_DIR;                   /* uid, gid: root (0) */
        (*cookie)++;
        return 1;
    }
    /* Then the files. */
    for (; *cookie < 2 * (uint64_t)total; (*cookie)++) {
        size_t i = (size_t)(*cookie - total);
        if (strcmp(boot_module_folder(i), dir) != 0)
            continue;
        struct file_info info;
        file_info_of(i, &info);
        memset(out, 0, sizeof *out);
        strlcpy(out->name, boot_module_name(i), sizeof out->name);
        out->type = info.type;
        out->attributes = info.attributes;
        out->size = info.size;
        out->mode = info.mode;
        out->uid = info.uid;
        out->gid = info.gid;
        (*cookie)++;
        return 1;
    }
    return 0;
}

static int bootfs_fstat(struct vfs_file *file, struct file_info *out)
{
    if (is_dir(file))
        dir_info(out);
    else
        file_info_of(module_of(file), out);
    return 0;
}

static int bootfs_stat(struct filesystem *fs, const char *path, struct file_info *out)
{
    size_t index = 0;
    char dir[FOLDER_MAX];
    switch (find(folder_of(fs), path, &index, dir)) {
    case FOUND_FILE:
        file_info_of(index, out);
        return 0;
    case FOUND_DIR:
        dir_info(out);
        return 0;
    case FOUND_NOTHING:
        break;
    }
    return -ENOENT;
}

static int read_only_name_op(struct filesystem *fs, const char *path)
{
    (void)fs; (void)path;
    return -EROFS;
}

static int bootfs_rename(struct filesystem *fs, const char *from, const char *to)
{
    (void)fs; (void)from; (void)to;
    return -EROFS;
}

static int bootfs_sync(struct filesystem *fs)
{
    (void)fs;
    return 0;
}

static int bootfs_statfs(struct filesystem *fs, struct fs_info *out)
{
    memset(out, 0, sizeof *out);
    strlcpy(out->type, "bootfs", sizeof out->type);
    const char *root = folder_of(fs);
    for (size_t i = 0; i < boot_module_total(); i++) {
        const char *folder = boot_module_folder(i);
        if (strcmp(folder, root) != 0 && !is_below(folder, root))
            continue;
        size_t size;
        boot_module_data(i, &size);
        out->total_bytes += size;
    }
    out->block_size = 1;
    out->read_only = 1;
    return 0;
}

static void bootfs_unmount(struct filesystem *fs)
{
    (void)fs;
}

static const struct fs_ops bootfs_ops = {
    .open = bootfs_open, .close = bootfs_close, .read = bootfs_read,
    .write = bootfs_write, .truncate = bootfs_truncate, .readdir = bootfs_readdir,
    .fstat = bootfs_fstat, .stat = bootfs_stat, .mkdir = read_only_name_op,
    .unlink = read_only_name_op, .rmdir = read_only_name_op, .rename = bootfs_rename,
    .sync = bootfs_sync, .statfs = bootfs_statfs, .unmount = bootfs_unmount,
};

struct filesystem *bootfs_create(const char *folder)
{
    struct filesystem *fs = kzalloc(sizeof *fs);
    if (fs == NULL)
        return NULL;
    /* `folder` is one of the constant names in proc/programs.h: it lives
     * forever, so the filesystem can keep the pointer. */
    vfs_filesystem_init(fs, &bootfs_ops, "bootfs", (void *)folder);
    fs->one_name = true;                /* one name per entry (vfs.h) */
    fs->read_only = true;
    return fs;
}
