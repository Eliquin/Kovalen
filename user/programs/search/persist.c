/*
 * persist.c - the saved index on the disk (search.h; store.c is the
 * format).
 *
 * WHERE: ~/.search/index - in the person's own home, which the kernel
 * shows to nobody but them and root (src/session/homes.h). The folder
 * is made 0700 and the file 0600 as well, for file systems that keep
 * modes. The index holds only names this person could list when it was
 * built - the walk runs with their rights, and a folder they may not
 * open is skipped - so it tells them nothing they couldn't see anyway.
 * A file that isn't theirs (another owner, or another uid in its header)
 * is not used.
 *
 * SAVING is atomic, as Music's library cache does it: the new index is
 * written to index.new and synced, the old file renamed to index.old,
 * index.new renamed into place, index.old deleted. A crash at any moment
 * leaves a whole file: loading takes index.old when index is missing
 * (the crash came between the two renames).
 *
 * LOADING reads the whole file into one block and checks it
 * (store_decode); a damaged, cut-short or other-version file is refused
 * with the reason, and Search builds the index again, which replaces it.
 */
#include "search.h"

#define INDEX_FILE  "index"

static bool home_of_me(char *out, size_t size, uint32_t *uid)
{
    struct account_entry me;
    if (identity(&me) < 0)
        return false;
    me.name[sizeof me.name - 1] = '\0';
    if (me.name[0] == '\0' || strchr(me.name, '/') != NULL)
        return false;
    if (uid != NULL)
        *uid = me.uid;
    return snprintf(out, size, "/home/%s", me.name) < size;
}

uint32_t persist_uid(void)
{
    struct account_entry me;
    return identity(&me) == 0 ? me.uid : 0xFFFFFFFFu;
}

static char folder_override[SEARCH_PLACE_MAX];

void persist_set_folder(const char *folder)
{
    strlcpy(folder_override, folder != NULL ? folder : "", sizeof folder_override);
}

bool persist_folder(char *out, size_t size)
{
    if (folder_override[0] != '\0')
        return strlcpy(out, folder_override, size) < size;
    char home[SEARCH_PLACE_MAX];
    if (!home_of_me(home, sizeof home, NULL))
        return false;
    struct file_info info;
    if (file_stat(home, &info) < 0 || info.type != FILE_TYPE_DIR)
        return false;
    return snprintf(out, size, "%s/.search", home) < size;
}

static bool file_path(char *out, size_t size, const char *suffix)
{
    char folder[SEARCH_PLACE_MAX];
    if (!persist_folder(folder, sizeof folder))
        return false;
    return snprintf(out, size, "%s/" INDEX_FILE "%s", folder, suffix) < size;
}

static bool exists(const char *path)
{
    struct file_info info;
    return file_stat(path, &info) == 0;
}

static int write_all(int h, const void *data, size_t size)
{
    const uint8_t *p = data;
    while (size > 0) {
        long n = file_write(h, p, size > (1u << 20) ? (1u << 20) : size);
        if (n <= 0)
            return n < 0 ? (int)n : -ENOSPC;
        p += n;
        size -= (size_t)n;
    }
    return 0;
}

int persist_save(const struct index *ix, uint32_t options_hash)
{
    char folder[SEARCH_PLACE_MAX], path[SEARCH_PATH_MAX], fresh[SEARCH_PATH_MAX],
         old[SEARCH_PATH_MAX];
    if (!persist_folder(folder, sizeof folder) || !file_path(path, sizeof path, "") ||
        !file_path(fresh, sizeof fresh, ".new") || !file_path(old, sizeof old, ".old"))
        return -ENOENT;
    if (!exists(folder)) {
        int err = dir_create(folder);
        if (err < 0 && err != -EEXIST)
            return err;
    }
    /* Private, where the file system keeps modes (-ENOSYS elsewhere: the
     * home around it is private anyway). */
    file_chmod(folder, FILE_MODE_OWNER_R | FILE_MODE_OWNER_W | FILE_MODE_OWNER_X);

    struct store_meta meta = { persist_uid(), options_hash };
    struct store_header h;
    store_header_make(ix, &meta, &h);
    struct store_part parts[8];
    size_t n = store_parts(ix, &h, parts);

    int fd = file_open(fresh, FILE_WRITE | FILE_CREATE | FILE_TRUNCATE);
    if (fd < 0)
        return fd;
    file_chmod(fresh, FILE_MODE_OWNER_R | FILE_MODE_OWNER_W);
    int err = 0;
    for (size_t i = 0; i < n && err == 0; i++)
        if (parts[i].size > 0)
            err = write_all(fd, parts[i].data, parts[i].size);
    int close_err = handle_close(fd);
    if (err == 0)
        err = close_err;
    if (err == 0)
        err = fs_sync_path(fresh);
    if (err < 0) {
        file_delete(fresh);
        return err;
    }
    bool had = exists(path);
    if (had) {
        file_delete(old);
        if ((err = file_rename(path, old)) < 0) {
            file_delete(fresh);
            return err;
        }
    }
    if ((err = file_rename(fresh, path)) < 0) {
        if (had)
            file_rename(old, path);
        file_delete(fresh);
        return err;
    }
    /* The new name on the disk before the old file's space is given back
     * (FAT frees clusters in a sector written before the directory's). */
    fs_sync_path(path);
    if (had)
        file_delete(old);
    return 0;
}

int persist_load(struct index *ix, uint32_t *options_hash, char *why, size_t why_size)
{
    char path[SEARCH_PATH_MAX];
    why[0] = '\0';
    if (!file_path(path, sizeof path, "")) {
        snprintf(why, why_size, "no home folder");
        return -ENOENT;
    }
    if (!exists(path)) {
        /* A save that stopped between its renames left only the old one. */
        char old[SEARCH_PATH_MAX];
        if (!file_path(old, sizeof old, ".old") || !exists(old))
            return -ENOENT;
        file_rename(old, path);
    }
    int fd = file_open(path, FILE_READ | FILE_NOFOLLOW);
    if (fd < 0) {
        snprintf(why, why_size, "can't open it: %s", error_name(fd));
        return fd;
    }
    struct file_info info;
    int err = file_fstat(fd, &info);
    uint32_t me = persist_uid();
    if (err == 0 && (info.type != FILE_TYPE_FILE || info.uid != me)) {
        snprintf(why, why_size, "it isn't a file of yours");
        err = -EPERM;
    } else if (err == 0 && info.size > STORE_MAX_BYTES) {
        snprintf(why, why_size, "it is too big (%lu bytes)", (unsigned long)info.size);
        err = -EFBIG;
    }
    void *buffer = NULL;
    size_t size = (size_t)info.size;
    if (err == 0) {
        buffer = malloc(size ? size : 1);
        if (buffer == NULL) {
            snprintf(why, why_size, "not enough memory for it");
            err = -ENOMEM;
        }
    }
    size_t got = 0;
    while (err == 0 && got < size) {
        long n = file_read(fd, (uint8_t *)buffer + got, size - got);
        if (n < 0) {
            snprintf(why, why_size, "can't read it: %s", error_name((int)n));
            err = (int)n;
        } else if (n == 0) {
            break;
        }
        got += n > 0 ? (size_t)n : 0;
    }
    handle_close(fd);
    if (err < 0) {
        free(buffer);
        return err;
    }
    struct store_meta meta;
    int r = store_decode(buffer, got, ix, &meta);
    if (r == STORE_OK && meta.uid != me) {
        index_free(ix);                         /* frees the buffer too */
        snprintf(why, why_size, "it is somebody else's index");
        return -EPERM;
    }
    if (r != STORE_OK) {
        free(buffer);
        snprintf(why, why_size, "%s", store_error_text(r));
        return -EINVAL;
    }
    if (options_hash != NULL)
        *options_hash = meta.options_hash;
    return 0;
}
