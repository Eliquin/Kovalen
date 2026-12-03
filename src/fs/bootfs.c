/*
 * bootfs.c - the programs the bootloader loaded, as a read-only directory.
 *
 * Mounted at /bin. Each boot module (see proc/programs.c) appears as a
 * file; reading it reads the module's memory directly. Nothing can be
 * changed. This is how `run hello` finds /bin/hello, even on a computer
 * without a disk.
 */
#include "fs/vfs.h"
#include "proc/programs.h"
#include "mm/kheap.h"
#include "lib/string.h"
#include "lib/errno.h"

/* file->node: (index + 1) of the program; 0 means the directory itself. */
#define NODE_DIR ((void *)0)

static int find(const char *path, size_t *index_out)
{
    for (size_t i = 0; i < program_count(); i++) {
        if (strcmp(program_name(i), path) == 0) {
            *index_out = i;
            return 0;
        }
    }
    return strchr(path, '/') ? -ENOTDIR : -ENOENT;
}

static int bootfs_open(struct filesystem *fs, const char *path, unsigned flags,
                       struct vfs_file *file)
{
    (void)fs;
    if (flags & (FILE_WRITE | FILE_CREATE | FILE_TRUNCATE))
        return -EROFS;
    if (*path == '\0') {
        file->node = NODE_DIR;
        file->type = FILE_TYPE_DIR;
        return 0;
    }
    size_t index;
    int err = find(path, &index);
    if (err < 0)
        return err;
    file->node = (void *)(index + 1);
    file->type = FILE_TYPE_FILE;
    return 0;
}

static void bootfs_close(struct vfs_file *file)
{
    (void)file;
}

static void module_data(struct vfs_file *file, const uint8_t **data, size_t *size)
{
    size_t index = (size_t)file->node - 1;
    const void *image;
    program_find(program_name(index), &image, size);
    *data = image;
}

static long bootfs_read(struct vfs_file *file, uint64_t offset, void *buffer, size_t size)
{
    const uint8_t *data;
    size_t total;
    module_data(file, &data, &total);
    if (offset >= total)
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

static void program_info(size_t index, struct file_info *out)
{
    const void *image;
    size_t size;
    program_find(program_name(index), &image, &size);
    out->type = FILE_TYPE_FILE;
    out->attributes = FILE_ATTR_READ_ONLY;
    out->size = size;
    out->modified = out->created = 0;
}

static int bootfs_readdir(struct vfs_file *file, uint64_t *cookie, struct file_entry *out)
{
    (void)file;
    if (*cookie >= program_count())
        return 0;
    size_t index = (size_t)*cookie;
    struct file_info info;
    program_info(index, &info);
    strlcpy(out->name, program_name(index), sizeof out->name);
    out->type = info.type;
    out->attributes = info.attributes;
    out->size = info.size;
    out->modified = 0;
    (*cookie)++;
    return 1;
}

static int bootfs_fstat(struct vfs_file *file, struct file_info *out)
{
    if (file->node == NODE_DIR) {
        *out = (struct file_info){ .type = FILE_TYPE_DIR, .attributes = FILE_ATTR_READ_ONLY };
        return 0;
    }
    program_info((size_t)file->node - 1, out);
    return 0;
}

static int bootfs_stat(struct filesystem *fs, const char *path, struct file_info *out)
{
    (void)fs;
    if (*path == '\0') {
        *out = (struct file_info){ .type = FILE_TYPE_DIR, .attributes = FILE_ATTR_READ_ONLY };
        return 0;
    }
    size_t index;
    int err = find(path, &index);
    if (err == 0)
        program_info(index, out);
    return err;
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
    (void)fs;
    memset(out, 0, sizeof *out);
    strlcpy(out->type, "bootfs", sizeof out->type);
    for (size_t i = 0; i < program_count(); i++) {
        struct file_info info;
        program_info(i, &info);
        out->total_bytes += info.size;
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

struct filesystem *bootfs_create(void)
{
    struct filesystem *fs = kzalloc(sizeof *fs);
    if (fs == NULL)
        return NULL;
    vfs_filesystem_init(fs, &bootfs_ops, "bootfs", NULL);
    fs->read_only = true;
    return fs;
}
