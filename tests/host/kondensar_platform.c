/*
 * kondensar_platform.c - Kondensar's platform layer (kz_internal.h,
 * "the platform layer") for Linux, so the library can be tested and
 * fuzzed on the build machine: the same calls user/lib/kondensar/
 * kz_platform.c makes on Kovalen, with POSIX underneath. Errors are
 * negative errno values, as on Kovalen.
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "kz_internal.h"
#include <errno.h>
#include <fcntl.h>
#include <unistd.h>
#include <dirent.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/vfs.h>
#include <time.h>

int kzp_open_read(const char *path, int *handle, uint64_t *size)
{
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0)
        return -errno;
    struct stat st;
    if (fstat(fd, &st) < 0) {
        int err = -errno;
        close(fd);
        return err;
    }
    *handle = fd;
    *size = (uint64_t)st.st_size;
    return 0;
}

int kzp_open_read_nofollow(const char *path, int *handle, uint64_t *size)
{
    int fd = open(path, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0)
        return -errno;
    struct stat st;
    if (fstat(fd, &st) < 0) {
        int err = -errno;
        close(fd);
        return err;
    }
    if (!S_ISREG(st.st_mode)) {
        close(fd);
        return S_ISDIR(st.st_mode) ? -EISDIR : -EINVAL;
    }
    *handle = fd;
    *size = (uint64_t)st.st_size;
    return 0;
}

long kzp_read_at(int handle, uint64_t offset, void *buffer, size_t size)
{
    ssize_t n = pread(handle, buffer, size, (off_t)offset);
    return n < 0 ? -errno : (long)n;
}

int kzp_create(const char *path, int *handle)
{
    int fd = open(path, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
    if (fd < 0)
        return -errno;
    *handle = fd;
    return 0;
}

int kzp_write(int handle, const void *data, size_t size)
{
    const char *p = data;
    while (size > 0) {
        ssize_t n = write(handle, p, size);
        if (n < 0) {
            if (errno == EINTR)
                continue;
            return -errno;
        }
        p += n;
        size -= (size_t)n;
    }
    return 0;
}

int kzp_seek(int handle, uint64_t offset)
{
    return lseek(handle, (off_t)offset, SEEK_SET) < 0 ? -errno : 0;
}

int kzp_truncate(int handle, uint64_t size)
{
    return ftruncate(handle, (off_t)size) < 0 ? -errno : 0;
}

void kzp_close(int handle)
{
    close(handle);
}

int kzp_lstat(const char *path, struct kzp_stat *out)
{
    struct stat st;
    if (lstat(path, &st) < 0)
        return -errno;
    out->type = S_ISREG(st.st_mode) ? KZP_FILE : S_ISDIR(st.st_mode) ? KZP_FOLDER
              : S_ISLNK(st.st_mode) ? KZP_LINK : KZP_OTHER;
    out->size = (uint64_t)st.st_size;
    out->modified = st.st_mtime;
    out->mode = st.st_mode & 07777;
    return 0;
}

int kzp_mkdir(const char *path)
{
    return mkdir(path, 0755) < 0 ? -errno : 0;
}

int kzp_unlink(const char *path)
{
    return unlink(path) < 0 ? -errno : 0;
}

int kzp_rename(const char *from, const char *to, char *stranded, size_t size, char *kept,
               size_t kept_size)
{
    if (stranded != NULL && size > 0)
        stranded[0] = '\0';               /* POSIX rename replaces in one step */
    if (kept != NULL && kept_size > 0)
        kept[0] = '\0';                   /* so nothing is moved aside */
    return rename(from, to) < 0 ? -errno : 0;
}

/* On the build machine a sync is a no-op by default: the host tests and
 * fuzzers never need their files to survive a power cut, and syncing the
 * build machine's disk for every fuzz run would slow it to a crawl.
 * KZ_HOST_SYNC=1 makes it a real syncfs of the file system `path` is on;
 * KZ_HOST_SYNC_FAIL=1 makes it fail with EIO (a disk that lost writes),
 * which the host tests use to check what create, add and extract do then. */
int kzp_sync(const char *path)
{
    const char *fail = getenv("KZ_HOST_SYNC_FAIL");
    if (fail != NULL && fail[0] == '1')
        return -EIO;
    const char *real = getenv("KZ_HOST_SYNC");
    if (real == NULL || real[0] != '1')
        return 0;
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0)
        return -errno;
    int err = syncfs(fd) < 0 ? -errno : 0;
    close(fd);
    return err;
}

/* fsync of one file or folder, under the same switches as kzp_sync. */
static int host_fsync(int fd)
{
    const char *fail = getenv("KZ_HOST_SYNC_FAIL");
    if (fail != NULL && fail[0] == '1')
        return -EIO;
    const char *real = getenv("KZ_HOST_SYNC");
    if (real == NULL || real[0] != '1')
        return 0;
    return fsync(fd) < 0 ? -errno : 0;
}

int kzp_file_sync(int handle)
{
    return host_fsync(handle);
}

int kzp_sync_folder(const char *path)
{
    int fd = open(path, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (fd < 0)
        return -errno;
    int err = host_fsync(fd);
    close(fd);
    return err;
}

int kzp_chmod(const char *path, uint32_t mode)
{
    return chmod(path, mode) < 0 ? -errno : 0;
}

int kzp_fs_info(const char *path, struct kzp_fs *out)
{
    struct statvfs v;
    struct statfs f;
    if (statvfs(path, &v) < 0 || statfs(path, &f) < 0)
        return -errno;
    memset(out, 0, sizeof *out);
    out->free_bytes = (uint64_t)v.f_bavail * v.f_frsize;
    out->block_size = (uint32_t)v.f_frsize;
    out->read_only = (v.f_flag & ST_RDONLY) != 0;
    out->fat32 = f.f_type == 0x4d44;            /* MSDOS_SUPER_MAGIC */
    out->windows_names = out->fat32;
    /* Tests ask for the FAT rules on any folder with this variable. */
    const char *pretend = getenv("KZ_HOST_PRETEND_FAT");
    if (pretend != NULL && pretend[0] == '1')
        out->fat32 = out->windows_names = true;
    /* ... and a small disk with this one (bytes free). */
    const char *free_bytes = getenv("KZ_HOST_FREE_BYTES");
    if (free_bytes != NULL && free_bytes[0] != '\0')
        out->free_bytes = strtoull(free_bytes, NULL, 10);
    return 0;
}

/* Open folders: the handle is an index into this table. */
static DIR *dirs[64];

static DIR *dir_of(int handle)
{
    return handle >= 0 && handle < 64 ? dirs[handle] : NULL;
}

int kzp_dir_open(const char *path, int *handle)
{
    for (int i = 0; i < 64; i++) {
        if (dirs[i] != NULL)
            continue;
        DIR *d = opendir(path);
        if (d == NULL)
            return -errno;
        dirs[i] = d;
        *handle = i;
        return 0;
    }
    return -EMFILE;
}

int kzp_dir_next(int handle, char *name, size_t size, int *type)
{
    DIR *d = dir_of(handle);
    for (;;) {
        errno = 0;
        struct dirent *e = readdir(d);
        if (e == NULL)
            return errno != 0 ? -errno : 0;
        if (strcmp(e->d_name, ".") == 0 || strcmp(e->d_name, "..") == 0)
            continue;
        kz_strlcpy(name, e->d_name, size);
        struct stat st;
        if (fstatat(dirfd(d), e->d_name, &st, AT_SYMLINK_NOFOLLOW) < 0)
            *type = KZP_OTHER;
        else
            *type = S_ISREG(st.st_mode) ? KZP_FILE : S_ISDIR(st.st_mode) ? KZP_FOLDER
                  : S_ISLNK(st.st_mode) ? KZP_LINK : KZP_OTHER;
        return 1;
    }
}

void kzp_dir_close(int handle)
{
    DIR *d = dir_of(handle);
    if (d != NULL) {
        closedir(d);
        dirs[handle] = NULL;
    }
}

int kzp_getcwd(char *out, size_t size)
{
    return getcwd(out, size) == NULL ? -errno : 0;
}

int64_t kzp_now(void)
{
    return (int64_t)time(NULL);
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
    return strerror(-os_error);
}

int kz_status_from_os(int os_error)
{
    switch (-os_error) {
    case ENOSPC: return KZ_ERR_NO_SPACE;
    case ENOMEM: return KZ_ERR_NO_MEMORY;
    case ENOENT: return KZ_ERR_NOT_FOUND;
    case EEXIST: return KZ_ERR_EXISTS;
    case ENAMETOOLONG: return KZ_ERR_NAME_TOO_LONG;
    case EFBIG: return KZ_ERR_TOO_BIG_FOR_FS;
    case ELOOP: return KZ_ERR_LINK;
    default: return KZ_ERR_IO;
    }
}
