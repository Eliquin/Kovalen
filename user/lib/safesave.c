/*
 * safesave.c - saving a file so that nothing can lose it (kovalen.h,
 * "Saving a file safely"; docs/SAFE_SAVING.md).
 *
 * Writing over a file in place loses it when anything goes wrong half
 * way: the disk fills, a USB stick is pulled, the power goes. So:
 *
 *   1. the new content goes into a NEW file next to the old one,
 *      "PATH.kvsave-N" (or "kvsave-N.tmp" in the same folder when the
 *      name would be too long), made with FILE_EXCLUSIVE so it is never
 *      a file (or a link) someone else made meanwhile, and FILE_PRIVATE:
 *      mode 0600 in the same step as the create, so no other account can
 *      open it and read the new content while it goes in (audit 14, M2;
 *      the kernel's vfs_temp_beside does the same for its own saves);
 *   2. it is synced (file_sync): its data on the disk before any name
 *      points at it - else a cut after step 3 could leave the name over
 *      an empty or short file;
 *   3. while it is still open, it gets the old file's permissions (a
 *      new file: 0644) and, when root saves, the old file's owner and
 *      group - beneath its folder with FILE_BENEATH_RIGHTS, which sets
 *      them only if the name is still the file this program holds: a link
 *      swapped in as the temporary, or a hard link to another file put
 *      there after a close, is refused, never changed through (fresh
 *      review of audit 14, F1); then it is closed; a mode or owner that
 *      can't be set fails the save, as in vfs_temp_settle; FAT and exFAT,
 *      which keep no rights per file, are not an error - and file_replace
 *      puts it in the old one's place in one step (SYS_FILE_REPLACE: the
 *      kernel changes the one directory entry that says which data the
 *      name has, in one sector write; ext4 in one journal transaction).
 *
 * Any failure before step 3 deletes the new file and leaves the old one
 * as it was. A cut before step 3 can leave the new file under its
 * temporary name, never the old name missing.
 */
#include "kovalen.h"

int file_save_fail_step;

#define NEW_FILE_MODE 0644u             /* a file that wasn't there before  */

/* Fail now, if a self-test asked for it at this step (once). */
static bool failing_at(int step)
{
    if (file_save_fail_step != step)
        return false;
    file_save_fail_step = 0;
    return true;
}

static int make_temp(struct file_save *s)
{
    /* The folder, for the short form. */
    const char *slash = strrchr(s->path, '/');
    size_t folder = slash != NULL ? (size_t)(slash - s->path) + 1 : 0;
    long pid = getpid();
    for (int i = 0; i < 100; i++) {
        size_t n = (size_t)snprintf(s->temp, sizeof s->temp, "%s.kvsave-%ld-%d", s->path,
                                    pid, i);
        if (n >= sizeof s->temp || strlen(s->path + folder) + 24 >= FILE_NAME_MAX)
            n = (size_t)snprintf(s->temp, sizeof s->temp, "%.*skvsave-%ld-%d.tmp",
                                 (int)folder, s->path, pid, i);
        if (n >= sizeof s->temp)
            return -ENAMETOOLONG;
        int h = file_open(s->temp, FILE_WRITE | FILE_CREATE | FILE_EXCLUSIVE | FILE_NOFOLLOW |
                                       FILE_PRIVATE);
        if (h != -EEXIST) {
            if (h >= 0)
                s->handle = h;
            return h < 0 ? h : 0;
        }
    }
    return -EEXIST;
}

int file_save_begin(struct file_save *s, const char *path)
{
    memset(s, 0, sizeof *s);
    s->handle = -1;
    if (path == NULL || path[0] == '\0')
        return -EINVAL;
    if (strlen(path) >= sizeof s->path)
        return -ENAMETOOLONG;
    strlcpy(s->path, path, sizeof s->path);
    struct file_info info;
    int err = file_stat(path, &info);
    if (err == 0) {
        if (info.type == FILE_TYPE_DIR)
            return -EISDIR;
        if (info.attributes & FILE_ATTR_READ_ONLY)
            return -EACCES;
        s->replacing = true;
        s->mode = info.mode & FILE_MODE_BITS;
        s->uid = info.uid;
        s->gid = info.gid;
    } else if (err == -ENOENT) {
        s->mode = NEW_FILE_MODE;        /* as one made with file_open    */
    } else {
        return err;
    }
    return make_temp(s);
}

int file_save_write(struct file_save *s, const void *data, size_t size)
{
    const char *p = data;
    while (size > 0) {
        long n = file_write(s->handle, p, size);
        if (n < 0)
            return (int)n;
        if (n == 0)
            return -EIO;                    /* no progress: don't loop forever */
        p += n;
        size -= (size_t)n;
    }
    return 0;
}

void file_save_abort(struct file_save *s)
{
    if (s->handle >= 0)
        handle_close(s->handle);
    s->handle = -1;
    if (s->temp[0] != '\0')
        file_delete(s->temp);
    s->temp[0] = '\0';
}

/* -ENOSYS (FAT, exFAT: the place decides the rights) is not an error. */
static int rights_result(int err)
{
    return err == -ENOSYS ? 0 : err;
}

/*
 * The temporary, private until now and still open, gets the rights the
 * file keeps, in one call beneath its folder (FILE_BENEATH_RIGHTS) that
 * acts only if the name is still the file s->handle is open on: someone
 * who may write the folder and swaps the temporary for a link or a hard
 * link to another file gets the save failed (-ELOOP, -ESTALE), never
 * root's chown or chmod applied to that file (audit 14; its fresh
 * review, F1: by name after the close, a hard link could be put there).
 */
static int settle_rights(const struct file_save *s)
{
    char folder[FILE_PATH_MAX];
    const char *slash = strrchr(s->temp, '/');
    const char *name = slash != NULL ? slash + 1 : s->temp;
    if (slash == NULL)
        strlcpy(folder, ".", sizeof folder);
    else if (slash == s->temp)
        strlcpy(folder, "/", sizeof folder);
    else
        snprintf(folder, sizeof folder, "%.*s", (int)(slash - s->temp), s->temp);
    int base = file_open(folder, FILE_READ | FILE_DIRECTORY);
    if (base < 0)
        return base;
    int err = 0;
    /* s->mode 0: the caller set the temporary's mode itself (file_chmod
     * on s->temp, e.g. private over an old 0644 file) - keep it, as
     * before audit 14 (kovalen.h). */
    struct file_rights rights = { s->mode != 0 ? s->mode : FILE_RIGHTS_KEEP, FILE_RIGHTS_KEEP,
                                  FILE_RIGHTS_KEEP, 0 };
    if (s->replacing) {
        struct account_entry me;
        err = identity(&me);
        struct file_info now;
        if (err == 0 && me.uid == 0)
            err = file_fstat(s->handle, &now);
        if (err == 0 && me.uid == 0 && (now.uid != s->uid || now.gid != s->gid)) {
            rights.uid = s->uid;
            rights.gid = s->gid;
        }
    }
    /* Nothing to set (mode 0 and the owner as it is): no call - the
     * kernel refuses one that changes nothing (-EINVAL). */
    bool nothing = rights.mode == FILE_RIGHTS_KEEP && rights.uid == FILE_RIGHTS_KEEP &&
                   rights.gid == FILE_RIGHTS_KEEP;
    if (err == 0 && !nothing)
        err = rights_result(file_rights_beneath(base, name, s->handle, &rights));
    handle_close(base);
    return err;
}

int file_save_seal(struct file_save *s)
{
    if (s->handle < 0)
        return -EBADF;
    int err = failing_at(FILE_SAVE_FAIL_SYNC) ? -EIO : file_sync(s->handle);
    /* The old file's rights (step 3 above), through the open handle. */
    if (err == 0)
        err = failing_at(FILE_SAVE_FAIL_RIGHTS) ? -EIO : settle_rights(s);
    int closed = handle_close(s->handle);
    s->handle = -1;
    if (err == 0)
        err = closed;
    if (err < 0) {
        file_delete(s->temp);
        s->temp[0] = '\0';
    }
    return err;
}

int file_save_put_in_place(struct file_save *s)
{
    if (s->handle >= 0 || s->temp[0] == '\0')
        return -EBADF;                  /* not sealed, or finished */
    int err = failing_at(FILE_SAVE_FAIL_REPLACE) ? -EIO : file_replace(s->temp, s->path);
    if (err == 0)
        s->temp[0] = '\0';
    return err;                         /* failed: still at s->temp */
}

int file_save_commit(struct file_save *s)
{
    int err = file_save_seal(s);
    if (err < 0)
        return err;
    err = file_save_put_in_place(s);
    if (err < 0) {
        file_delete(s->temp);
        s->temp[0] = '\0';
    }
    return err;
}

int file_save_atomic(const char *path, const void *data, size_t size)
{
    struct file_save s;
    int err = file_save_begin(&s, path);
    if (err < 0)
        return err;
    err = file_save_write(&s, data, size);
    if (err < 0) {
        file_save_abort(&s);
        return err;
    }
    return file_save_commit(&s);
}
