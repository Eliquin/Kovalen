/*
 * store.c - Contacts' file on the disk (app.h): read whole, saved safely.
 *
 * Reading uses the C library (musl on Kovalen, the build machine's own in
 * the host test). Saving on Kovalen is file_save_atomic (docs/
 * SAFE_SAVING.md): a temporary file beside it, synced, then put in the
 * old one's place, so a power cut leaves the old file or the new one,
 * never half of either. The build machine's test does the same with
 * POSIX calls (CONTACTS_HOST).
 */
#include "app.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef CONTACTS_HOST
#  include <fcntl.h>
#  include <unistd.h>
#else
#  include "kovalen.h"
#endif

int contacts_store_read(const char *path, char **data, size_t *length)
{
    *data = NULL;
    *length = 0;
    FILE *f = fopen(path, "rb");
    if (f == NULL)
        return errno == ENOENT ? -ENOENT : -EIO;
    /* as big as the file says it is, and one byte more to see it grow
     * while it is read; never more than the most it may hold */
    long size = fseek(f, 0, SEEK_END) == 0 ? ftell(f) : -1;
    if (size < 0 || fseek(f, 0, SEEK_SET) != 0) {
        fclose(f);
        return -EIO;
    }
    if ((unsigned long)size > CONTACTS_FILE_MAX) {
        fclose(f);
        return -E2BIG;
    }
    size_t room = (size_t)size + 1;
    char *buf = malloc(room);
    if (buf == NULL) {
        fclose(f);
        return -ENOMEM;
    }
    size_t n = fread(buf, 1, room, f);
    int bad = ferror(f);
    fclose(f);
    if (bad) {
        free(buf);
        return -EIO;
    }
    if (n == room) {                    /* it grew while being read */
        free(buf);
        return (size_t)size == CONTACTS_FILE_MAX ? -E2BIG : -EIO;
    }
    *data = buf;
    *length = n;
    return 0;
}

int contacts_store_save(const char *path, const void *data, size_t length)
{
#ifdef CONTACTS_HOST
    char temp[CONTACTS_PATH_MAX + 8];
    if (snprintf(temp, sizeof temp, "%s.new", path) >= (int)sizeof temp)
        return -ENAMETOOLONG;
    int fd = open(temp, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    if (fd < 0)
        return -errno;
    const char *p = data;
    size_t left = length;
    while (left > 0) {
        ssize_t w = write(fd, p, left);
        if (w <= 0) {
            close(fd);
            unlink(temp);
            return -EIO;
        }
        p += w;
        left -= (size_t)w;
    }
    if (fsync(fd) != 0 || close(fd) != 0 || rename(temp, path) != 0) {
        unlink(temp);
        return -EIO;
    }
    return 0;
#else
    return file_save_atomic(path, data, length);
#endif
}
