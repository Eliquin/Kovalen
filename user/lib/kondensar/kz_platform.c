/*
 * kz_platform.c - what Kondensar asks of Kovalen (kz_internal.h, "the
 * platform layer"): files, folders, links looked at but never followed,
 * the file system's free space and rules. Every function returns 0 or a
 * negative Kovalen error, which kz_os_error_name turns into words.
 */
#include "kz_internal.h"

static int open_read(const char *path, uint32_t flags, int *handle, uint64_t *size)
{
    int h = file_open(path, FILE_READ | flags);
    if (h < 0)
        return h;
    struct file_info info;
    int err = file_fstat(h, &info);
    if (err < 0) {
        handle_close(h);
        return err;
    }
    if (info.type != FILE_TYPE_FILE) {
        handle_close(h);
        return -EISDIR;
    }
    *handle = h;
    *size = info.size;
    return 0;
}

int kzp_open_read(const char *path, int *handle, uint64_t *size)
{
    return open_read(path, 0, handle, size);
}

int kzp_open_read_nofollow(const char *path, int *handle, uint64_t *size)
{
    return open_read(path, FILE_NOFOLLOW, handle, size);
}

long kzp_read_at(int handle, uint64_t offset, void *buffer, size_t size)
{
    int64_t at = file_seek(handle, (int64_t)offset, SEEK_SET);
    if (at < 0)
        return (long)at;
    return file_read(handle, buffer, size);
}

int kzp_create(const char *path, int *handle)
{
    /* Private from the first moment (K1250): kz_create widens it to what
     * its sources allow; extraction to its own mode. */
    int h = file_open(path, FILE_WRITE | FILE_CREATE | FILE_EXCLUSIVE | FILE_NOFOLLOW |
                            FILE_PRIVATE);
    if (h < 0)
        return h;
    *handle = h;
    return 0;
}

int kzp_write(int handle, const void *data, size_t size)
{
    const uint8_t *p = data;
    while (size > 0) {
        long n = file_write(handle, p, size);
        if (n < 0)
            return (int)n;
        if (n == 0)
            return -ENOSPC;
        p += n;
        size -= (size_t)n;
    }
    return 0;
}

int kzp_seek(int handle, uint64_t offset)
{
    int64_t at = file_seek(handle, (int64_t)offset, SEEK_SET);
    return at < 0 ? (int)at : 0;
}

int kzp_truncate(int handle, uint64_t size)
{
    return file_truncate(handle, size);
}

void kzp_close(int handle)
{
    handle_close(handle);
}

int kzp_lstat(const char *path, struct kzp_stat *out)
{
    struct file_info info;
    int err = file_lstat(path, &info);
    if (err < 0)
        return err;
    out->type = info.type == FILE_TYPE_FILE ? KZP_FILE : info.type == FILE_TYPE_DIR ? KZP_FOLDER
              : info.type == FILE_TYPE_LINK ? KZP_LINK : KZP_OTHER;
    out->size = info.size;
    out->modified = info.modified;
    out->mode = info.mode;
    return 0;
}

int kzp_mkdir(const char *path)
{
    return dir_create(path);
}

int kzp_unlink(const char *path)
{
    return file_delete(path);
}

/* Rename, replacing a file (or link) of the new name - which some file
 * systems refuse (FAT, exFAT, the RAM file system: -EEXIST). A file is
 * then replaced in one step a power cut can't leave half done
 * (file_replace: the old file or the new one under the name, never
 * neither). Where that is not there (-ENOSYS), and for a link, the old
 * one is moved aside first, and put back if the rename still fails, so
 * `to` is never lost; it is deleted only once `from` has its name - or
 * left to the caller (`kept`), who deletes it once the new name is on the
 * disk. A folder is never replaced. */
int kzp_rename(const char *from, const char *to, char *stranded, size_t size, char *kept,
               size_t kept_size)
{
    if (stranded != NULL && size > 0)
        stranded[0] = '\0';
    if (kept != NULL && kept_size > 0)
        kept[0] = '\0';
    int err = file_rename(from, to);
    if (err != -EEXIST)
        return err;
    struct file_info info;
    if (file_lstat(to, &info) < 0 || info.type == FILE_TYPE_DIR)
        return err;
    if (info.type == FILE_TYPE_FILE) {
        err = file_replace(from, to);
        if (err != -ENOSYS)
            return err;
    }
    /* Move the old file aside under a name nobody else has: never delete a
     * file to make room (it could be another writer's, or the user's). */
    char aside[FILE_PATH_MAX];
    int moved = -EEXIST;
    for (unsigned attempt = 0; attempt < 100 && moved == -EEXIST; attempt++) {
        int n = snprintf(aside, sizeof aside, "%s.kz-old-%lu-%u", to,
                         (unsigned long)kzp_pid(), attempt);
        if (n < 0 || (size_t)n >= sizeof aside)
            return -ENAMETOOLONG;
        struct file_info taken;
        int check = file_lstat(aside, &taken);
        if (check == 0)
            continue;                       /* in use: try the next name */
        if (check != -ENOENT)
            return check;
        moved = file_rename(to, aside);     /* -EEXIST if someone took it meanwhile */
    }
    if (moved < 0)
        return moved;
    err = file_rename(from, to);
    if (err < 0) {
        if (file_rename(aside, to) < 0 && stranded != NULL && size > 0)
            snprintf(stranded, size, "%s", aside);   /* the caller says where it is */
        return err;
    }
    if (kept != NULL && kept_size > 0)
        snprintf(kept, kept_size, "%s", aside);
    else
        file_delete(aside);
    return 0;
}

/* The volume's cached data written: -EIO if it didn't all reach the disk.
 * A whole-volume sync, so Kondensar calls it once per archive written and
 * once per extraction; extraction syncs each file with kzp_file_sync. */
int kzp_sync(const char *path)
{
    return fs_sync_path(path);
}

int kzp_file_sync(int handle)
{
    return file_sync(handle);
}

int kzp_sync_folder(const char *path)
{
    int h = file_open(path, FILE_READ | FILE_DIRECTORY);
    if (h < 0)
        return h;
    int err = file_sync(h);
    handle_close(h);
    return err;
}

int kzp_chmod(const char *path, uint32_t mode)
{
    return file_chmod(path, mode);
}

int kzp_fs_info(const char *path, struct kzp_fs *out)
{
    struct fs_info info;
    int err = fs_info(path, &info);
    if (err < 0)
        return err;
    memset(out, 0, sizeof *out);
    out->free_bytes = info.free_bytes;
    out->block_size = info.block_size;
    out->read_only = info.read_only != 0;
    /* FAT12 and FAT16 have the same 4 GiB limit (and smaller volumes). */
    out->fat32 = strncmp(info.type, "fat", 3) == 0;
    out->windows_names = out->fat32 || strcmp(info.type, "exfat") == 0 ||
                         strcmp(info.type, "ntfs") == 0;
    return 0;
}

int kzp_dir_open(const char *path, int *handle)
{
    int h = file_open(path, FILE_READ | FILE_DIRECTORY);
    if (h < 0)
        return h;
    *handle = h;
    return 0;
}

int kzp_dir_next(int handle, char *name, size_t size, int *type)
{
    for (;;) {
        struct file_entry e;
        int n = dir_read(handle, &e);
        if (n <= 0)
            return n;
        if (strcmp(e.name, ".") == 0 || strcmp(e.name, "..") == 0)
            continue;
        kz_strlcpy(name, e.name, size);
        *type = e.type == FILE_TYPE_FILE ? KZP_FILE : e.type == FILE_TYPE_DIR ? KZP_FOLDER
              : e.type == FILE_TYPE_LINK ? KZP_LINK : KZP_OTHER;
        return 1;
    }
}

void kzp_dir_close(int handle)
{
    handle_close(handle);
}

int kzp_getcwd(char *out, size_t size)
{
    long n = getcwd(out, size);
    return n < 0 ? (int)n : 0;
}

int64_t kzp_now(void)
{
    int64_t seconds = 0;
    unix_time(&seconds);
    return seconds;
}

uint64_t kzp_pid(void)
{
    return (uint64_t)getpid();
}

bool kzp_is_not_found(int os_error)
{
    return os_error == -ENOENT;
}

bool kzp_is_exists(int os_error)
{
    return os_error == -EEXIST;
}

const char *kz_os_error_name(int os_error)
{
    return error_name(-os_error);
}

int kz_status_from_os(int os_error)
{
    switch (-os_error) {
    case ENOSPC:       return KZ_ERR_NO_SPACE;
    case ENOMEM:       return KZ_ERR_NO_MEMORY;
    case ENOENT:       return KZ_ERR_NOT_FOUND;
    case EEXIST:       return KZ_ERR_EXISTS;
    case ENAMETOOLONG: return KZ_ERR_NAME_TOO_LONG;
    case EFBIG:        return KZ_ERR_TOO_BIG_FOR_FS;
    case ELOOP:        return KZ_ERR_LINK;
    default:           return KZ_ERR_IO;
    }
}
