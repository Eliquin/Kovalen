/*
 * engine_kovalen.c - the transfer engine's disk side on Kovalen (the
 * table of functions in engine.h, `struct te_fs`).
 *
 * Every name the engine gives is below a folder opened once (te_open's
 * bases), and every call here is the kernel's confined form of it (K3,
 * abi/file.h FILE_BENEATH_*): the last part of a name is never followed,
 * and nothing ever leaves the base, whatever a link or a rename done
 * meanwhile by someone else says. The checks that only the kernel can
 * make without a race are made there: a rename never replaces (-EEXIST);
 * Replace is atomic and refuses a link or a file changed since the
 * person decided (K2, NOFOLLOW and EXPECT); the read-back of a verify
 * comes from the disk, around every cache (K4, FILE_FROM_MEDIA).
 *
 * The rest is plain: reads and writes at an offset (a seek, then the
 * call; each handle is used by one thread only), the times through
 * SYS_FILE_TIMES on the handle, the volume from SYS_FS_INFO, threads,
 * a mutex and a condition for the reader thread's ring, and the journal
 * as a file appended to, synced, and replaced whole by safe saving.
 *
 * Not in the host build (the engine's host test has its own disk).
 */
#ifndef TRANSFER_HOST
#include "kovalen.h"
#include "fileops/fileops.h"
#include "transfer/engine_kovalen.h"

/* ------------------------------------------------------------ helpers -- */

static struct te_kovalen *self_of(void *ctx)
{
    return ctx;
}

/* The engine's handles are the kernel's; -1 is never given out. */

static uint8_t kind_of(uint32_t type)
{
    switch (type) {
    case FILE_TYPE_FILE: return TJ_FILE;
    case FILE_TYPE_DIR:  return TJ_DIR;
    case FILE_TYPE_LINK: return TJ_LINK;
    default:             return 0;              /* a device etc.: not copied */
    }
}

static void stat_from(const struct file_details *d, struct te_stat *out)
{
    *out = (struct te_stat){
        .kind = kind_of(d->info.type),
        .size = d->info.type == FILE_TYPE_DIR ? 0 : d->info.size,
        .mtime = d->times.modified,
        .mtime_ns = d->times.modified_ns,
        .mode = d->info.mode & FILE_MODE_BITS,
    };
}

/* The path a base was opened by (for SYS_FS_INFO and the Trash, which
 * take paths). */
static const char *base_path(struct te_kovalen *k, int base)
{
    for (uint32_t i = 0; i < k->bases; i++)
        if (k->base[i].handle == base)
            return k->base[i].path;
    return NULL;
}

/* ----------------------------------------------------------- the calls -- */

static int kv_open_base(void *ctx, const char *abs_path, int *out)
{
    struct te_kovalen *k = self_of(ctx);
    size_t n = strlen(abs_path);
    if (abs_path[0] != '/' || n >= FILE_PATH_MAX)
        return -EINVAL;
    if (k->bases == k->base_capacity) {
        uint32_t grown = k->base_capacity ? k->base_capacity * 2 : 8;
        struct te_kovalen_base *bigger = realloc(k->base, grown * sizeof *bigger);
        if (bigger == NULL)
            return -ENOMEM;
        k->base = bigger;
        k->base_capacity = grown;
    }
    char *copy = malloc(n + 1);
    if (copy == NULL)
        return -ENOMEM;
    memcpy(copy, abs_path, n + 1);
    /* A folder, read only (the confined calls need FILE_READ), and not
     * a link in its last part: the person chose this very folder. */
    /* FILE_NO_LINKS: no lookup through it ever follows a link, so a
     * folder of the job swapped for a link by someone else fails
     * (-ELOOP) instead of leading the job elsewhere. */
    int h = file_open(abs_path, FILE_READ | FILE_DIRECTORY | FILE_NOFOLLOW | FILE_NO_LINKS);
    if (h < 0) {
        free(copy);
        return h;
    }
    k->base[k->bases++] = (struct te_kovalen_base){ h, copy };
    *out = h;
    return 0;
}

static int kv_lstat(void *ctx, int base, const char *rel, struct te_stat *out)
{
    (void)ctx;
    struct file_details d;
    int err = file_details_beneath(base, rel, false, &d);
    if (err == 0)
        stat_from(&d, out);
    return err;
}

static int kv_open_read(void *ctx, int base, const char *rel, bool from_media, int *out)
{
    (void)ctx;
    int h = file_open_beneath(base, rel, FILE_READ | FILE_NOFOLLOW |
                                         (from_media ? FILE_FROM_MEDIA : 0));
    if (h < 0)
        return h;
    *out = h;
    return 0;
}

static int kv_open_read_same(void *ctx, int base, const char *rel, int same_as, int *out)
{
    (void)ctx;
    int h = file_open_beneath_same(base, rel, FILE_READ | FILE_NOFOLLOW | FILE_FROM_MEDIA,
                                   same_as);
    if (h < 0)
        return h;
    *out = h;
    return 0;
}

/* FILE_PRIVATE (audit 16, r3 M1): the hidden copy is 0600 from the step
 * that creates it, so no other account can open it while the data goes
 * in (and keep the open past the chmod to the source's mode, which comes
 * only after the data is written and synced). Where the volume keeps no
 * modes (FAT, exFAT) the place decides, as before. */
static int kv_create(void *ctx, int base, const char *rel, int *out)
{
    (void)ctx;
    int h = file_open_beneath(base, rel, FILE_WRITE | FILE_CREATE | FILE_EXCLUSIVE |
                                         FILE_NOFOLLOW | FILE_PRIVATE);
    if (h < 0)
        return h;
    *out = h;
    return 0;
}

static int kv_open_dir(void *ctx, int base, const char *rel, int *out)
{
    (void)ctx;
    /* "." names the base itself (abi/file.h BENEATH). */
    int h = file_open_beneath(base, rel != NULL ? rel : ".",
                              FILE_READ | FILE_DIRECTORY | FILE_NOFOLLOW);
    if (h < 0)
        return h;
    *out = h;
    return 0;
}

static int kv_read_dir(void *ctx, int dir, char name[TJ_NAME_MAX])
{
    (void)ctx;
    struct file_entry entry;
    for (;;) {
        int r = dir_read(dir, &entry);
        if (r <= 0)
            return r;
        if (strcmp(entry.name, ".") == 0 || strcmp(entry.name, "..") == 0)
            continue;
        size_t n = strnlen(entry.name, sizeof entry.name);
        if (n == 0 || n >= TJ_NAME_MAX)
            return -ENAMETOOLONG;
        memcpy(name, entry.name, n);
        name[n] = '\0';
        return 1;
    }
}

static long kv_read(void *ctx, int handle, uint64_t offset, void *buffer, size_t size)
{
    (void)ctx;
    if (offset > INT64_MAX)
        return -EINVAL;
    int64_t at = file_seek(handle, (int64_t)offset, SEEK_SET);
    if (at < 0)
        return (long)at;
    return file_read(handle, buffer, size);
}

static long kv_write(void *ctx, int handle, uint64_t offset, const void *data, size_t size)
{
    (void)ctx;
    if (offset > INT64_MAX)
        return -EINVAL;
    int64_t at = file_seek(handle, (int64_t)offset, SEEK_SET);
    if (at < 0)
        return (long)at;
    return file_write(handle, data, size);
}

static int kv_sync(void *ctx, int handle)
{
    (void)ctx;
    return file_sync(handle);
}

static int kv_fstat(void *ctx, int handle, struct te_stat *out)
{
    (void)ctx;
    struct file_details d;
    int err = (int)syscall4(SYS_FILE_TIMES, FILE_TIMES_FSTAT, (uint64_t)handle, &d, 0);
    if (err == 0)
        stat_from(&d, out);
    return err;
}

static int kv_set_mtime(void *ctx, int handle, int64_t seconds, uint32_t ns)
{
    (void)ctx;
    struct file_times t = { .modified = seconds, .modified_ns = ns,
                            .accessed_ns = FILE_TIME_OMIT };
    return (int)syscall4(SYS_FILE_TIMES, FILE_TIMES_FSET, (uint64_t)handle, &t, 0);
}

static int kv_close(void *ctx, int handle)
{
    struct te_kovalen *k = self_of(ctx);
    /* A base closed leaves the table: its number may be given out again. */
    for (uint32_t i = 0; i < k->bases; i++)
        if (k->base[i].handle == handle) {
            free(k->base[i].path);
            k->base[i] = k->base[--k->bases];
            break;
        }
    return handle_close(handle);
}

static int kv_mkdir(void *ctx, int base, const char *rel)
{
    (void)ctx;
    return dir_create_beneath(base, rel);
}

static int kv_mkdir_private(void *ctx, int base, const char *rel)
{
    (void)ctx;
    return dir_create_beneath_private(base, rel);
}

static int kv_rename(void *ctx, int base, const char *from, const char *to)
{
    (void)ctx;
    return file_rename_beneath(base, from, to);
}

static int kv_replace(void *ctx, int base, const char *from, const char *to,
                      const struct te_stat *expect)
{
    (void)ctx;
    struct file_replace_expect x = { .size = expect->size, .modified = expect->mtime,
                                     .modified_ns = expect->mtime_ns };
    return file_replace_beneath(base, from, to, &x);
}

static int kv_unlink(void *ctx, int base, const char *rel)
{
    (void)ctx;
    return file_delete_beneath(base, rel);
}

static struct file_replace_expect expect_of(const struct te_stat *st)
{
    return (struct file_replace_expect){ .size = st->size, .modified = st->mtime,
                                         .modified_ns = st->mtime_ns };
}

static int kv_unlink_known(void *ctx, int base, const char *rel, const struct te_stat *expect)
{
    (void)ctx;
    struct file_replace_expect x = expect_of(expect);
    /* A link expected (K1453): removed only while it is still a link. */
    if (expect->kind == TJ_LINK) {
        x.modified = 0;
        x.modified_ns = 0;
        return file_delete_beneath_link(base, rel, &x);
    }
    return file_delete_beneath_known(base, rel, &x);
}

static int kv_rename_known(void *ctx, int base, const char *from, const char *to,
                           const struct te_stat *expect)
{
    (void)ctx;
    struct file_replace_expect x = expect_of(expect);
    return file_rename_beneath_known(base, from, to, &x);
}

static int kv_rmdir(void *ctx, int base, const char *rel)
{
    (void)ctx;
    return dir_delete_beneath(base, rel);
}

static int kv_symlink(void *ctx, int base, const char *rel, const char *target)
{
    (void)ctx;
    return file_symlink_beneath(base, rel, target);
}

static long kv_readlink(void *ctx, int base, const char *rel, char *out, size_t size)
{
    (void)ctx;
    return file_readlink_beneath(base, rel, out, size);
}

static int kv_chmod(void *ctx, int base, const char *rel, uint32_t mode)
{
    (void)ctx;
    return file_chmod_beneath(base, rel, mode & FILE_MODE_BITS);
}

/*
 * What the volume under `base` can keep. The file system's type decides
 * the rules (docs/TRANSFERS.md section 10, C5): FAT32 and exFAT ignore
 * case, refuse : * ? " < > | \ and a dot or space at the end, keep no
 * links and no permissions; FAT32's files end below 4 GiB and its times
 * step by 2 seconds. Its identity is the type, the label, the size and
 * the serial number (with the disk's name when it has no serial): enough
 * to tell a different stick in the same port, and to know the same stick
 * under another name.
 */
/* The serial number VOLUME_LIST gives the volume on `device` ("usb0p1"):
 * 0 and *serial (0: it has none), -ENODEV if the list doesn't hold it. */
#define VOLUMES_LISTED 64

static int volume_serial_of(const char *device, uint32_t *serial)
{
    struct volume_device *list = malloc(VOLUMES_LISTED * sizeof *list);
    if (list == NULL)
        return -ENOMEM;
    long n = volume_list(list, VOLUMES_LISTED);
    int err = n < 0 ? (int)n : -ENODEV;
    for (long i = 0; i < n && i < VOLUMES_LISTED; i++) {
        if (strncmp(list[i].name, device, sizeof list[i].name) == 0) {
            *serial = list[i].serial;
            err = 0;
            break;
        }
    }
    free(list);
    return err;
}

static int kv_volume(void *ctx, int base, struct te_volume *out)
{
    struct te_kovalen *k = self_of(ctx);
    const char *path = base_path(k, base);
    if (path == NULL)
        return -EBADF;
    struct fs_info info;
    int err = fs_info(path, &info);
    if (err < 0)
        return err;
    char type[sizeof info.type + 1], label[sizeof info.label + 1], device[sizeof info.device + 1];
    snprintf(type, sizeof type, "%.*s", (int)sizeof info.type, info.type);
    snprintf(label, sizeof label, "%.*s", (int)sizeof info.label, info.label);
    snprintf(device, sizeof device, "%.*s", (int)sizeof info.device, info.device);
    /* FAT12 and FAT16 ("fat12", "fat16": fat.c's fat_type_name) follow
     * FAT32's rules here too (audit 16: they were taken for a volume
     * with links, modes and case). NTFS keeps no modes Kovalen reads. */
    bool fat32 = strcmp(type, "fat32") == 0 || strcmp(type, "fat16") == 0 ||
                 strcmp(type, "fat12") == 0 || strcmp(type, "fat") == 0;
    bool exfat = strcmp(type, "exfat") == 0;
    bool ntfs = strcmp(type, "ntfs") == 0;
    *out = (struct te_volume){
        .free_bytes = info.free_bytes,
        .max_file = fat32 ? 0xFFFFFFFFull : 0,
        .time_step = fat32 ? 2 : 1,
        .case_blind = fat32 || exfat,
        .links = !(fat32 || exfat),
        .modes = !(fat32 || exfat || ntfs),
        .fat_names = fat32 || exfat,
        .read_only = info.read_only != 0,
    };
    /* K812: the volume's own serial number (FAT/exFAT/NTFS boot sector,
     * the first 32 bits of an ext4 UUID; VOLUME_LIST), so two sticks of
     * the same make, label and size are two volumes: a job resumed on
     * the other one pauses instead of going on there. */
    uint32_t serial = 0;
    err = device[0] != '\0' ? volume_serial_of(device, &serial) : 0;
    if (err < 0 && err != -ENODEV)
        return err;                     /* (not listed: a kind without one) */
    /* With a serial number the device name is left out ("*"): the same
     * stick may come back as another usbN (the first free name), and a
     * job on it must go on there (audit 16, r3 M5; te_volume_match still
     * takes ids recorded with the name). Without one, the device tells
     * two such volumes apart. */
    snprintf(out->id, sizeof out->id, "%s:%s:%s:%lu:%08x",
             serial != 0 ? "*" : device[0] ? device : "ram", type, label,
             (unsigned long)info.total_bytes, (unsigned)serial);
    return 0;
}

/* Two paths on one volume (the Trash renames, never copies: a Replace on
 * a USB stick doesn't fill the home disk with the old files). */
static bool same_volume(const char *a, const char *b)
{
    struct fs_info x, y;
    return fs_info(a, &x) == 0 && fs_info(b, &y) == 0 &&
           memcmp(x.type, y.type, sizeof x.type) == 0 &&
           memcmp(x.label, y.label, sizeof x.label) == 0 &&
           memcmp(x.device, y.device, sizeof x.device) == 0 && x.total_bytes == y.total_bytes;
}

/*
 * The Trash works by path. The engine gives it only the job's own hidden
 * name (.kt-JOB-ITEM.old), which it has just put there by a confined
 * rename and checked (replace_to_trash): so even if a folder was swapped
 * meanwhile, the path can only name a file of that job's making. Any
 * other name is refused here too.
 */
static int kv_trash(void *ctx, int base, const char *rel, const char *as_rel, char *name)
{
    struct te_kovalen *k = self_of(ctx);
    const char *root = base_path(k, base);
    if (root == NULL || k->trash[0] == '\0')
        return -ENOSYS;
    const char *last = strrchr(rel, '/');
    last = last != NULL ? last + 1 : rel;
    size_t n = strlen(last);
    if (strncmp(last, ".kt-", 4) != 0 || n < 8 || strcmp(last + n - 4, ".old") != 0)
        return -EINVAL;
    /* Its real name is in the same folder (the note can't send Restore
     * anywhere else), and is a name. */
    const char *as_last = strrchr(as_rel, '/');
    as_last = as_last != NULL ? as_last + 1 : as_rel;
    if ((size_t)(as_last - as_rel) != (size_t)(last - rel) ||
        strncmp(as_rel, rel, (size_t)(last - rel)) != 0 || !tj_name_ok(as_last))
        return -EINVAL;
    if (!same_volume(root, k->trash))
        return -EXDEV;
    char path[FILE_PATH_MAX], as[FILE_PATH_MAX];
    const char *top = strcmp(root, "/") == 0 ? "" : root;
    if ((size_t)snprintf(path, sizeof path, "%s/%s", top, rel) >= sizeof path ||
        (size_t)snprintf(as, sizeof as, "%s/%s", top, as_rel) >= sizeof as)
        return -ENAMETOOLONG;
    struct op_report report = { 0 };
    return trash_put_as(k->trash, path, as, name, TJ_NAME_MAX, &report, NULL);
}

/* The Trash's notes for TJ_TRASH / TJ_RESTORE jobs: trash.c's own, so
 * Files' Trash view reads what transferk writes (docs/TRANSFERS.md 14). */
static int kv_trash_note(void *ctx, const char *name, const char *origin)
{
    struct te_kovalen *k = self_of(ctx);
    return k->trash[0] == '\0' ? -ENOSYS : trash_note(k->trash, name, origin);
}

static int kv_trash_unnote(void *ctx, const char *name)
{
    struct te_kovalen *k = self_of(ctx);
    return k->trash[0] == '\0' ? -ENOSYS : trash_unnote(k->trash, name);
}

static int kv_trash_tidy(void *ctx)
{
    struct te_kovalen *k = self_of(ctx);
    return k->trash[0] == '\0' ? -ENOSYS : trash_tidy(k->trash);
}

/* ------------------------------------------------------------ journal -- */

/* The journal file whole, at most TE_JOURNAL_FILE_MAX bytes (a hostile
 * one is refused, -EFBIG): 0 and *data (malloc'd), or an error. */
static int read_whole(const char *path, char **data, size_t *size)
{
    *data = NULL;
    *size = 0;
    int h = file_open(path, FILE_READ | FILE_NOFOLLOW);
    if (h < 0)
        return h;
    struct file_info info;
    int err = file_fstat(h, &info);
    if (err == 0 && (info.type != FILE_TYPE_FILE || info.size > TE_JOURNAL_FILE_MAX))
        err = -EFBIG;
    char *buf = err == 0 ? malloc(info.size > 0 ? info.size : 1) : NULL;
    if (err == 0 && buf == NULL)
        err = -ENOMEM;
    size_t got = 0;
    while (err == 0 && got < info.size) {
        long n = file_read(h, buf + got, info.size - got);
        if (n < 0)
            err = (int)n;
        else if (n == 0)
            break;                      /* shorter than it said: what is there */
        else
            got += (size_t)n;
    }
    handle_close(h);
    if (err < 0) {
        free(buf);
        return err;
    }
    *data = buf;
    *size = got;
    return 0;
}

int te_kovalen_read_sealed(const char *path, const uint8_t key[TS_SEAL_KEY_SIZE],
                           const char *scope, uint64_t id, char **records, size_t *size,
                           struct te_seal_mark *mark)
{
    *records = NULL;
    *size = 0;
    char *raw;
    size_t raw_size, sealed_size;
    int err = read_whole(path, &raw, &raw_size);
    if (err < 0)
        return err;
    struct ts_seal state;
    err = ts_seal_open(key, scope, id, raw, raw_size, records, size, &sealed_size, &state);
    free(raw);
    if (err == 0 && mark != NULL) {
        ts_seal_line(&state, mark->line);
        mark->known = true;
        mark->pending = false;
    }
    if (err == 0)
        ts_seal_wipe(&state);
    return err;
}

/* The file's journal, opened with `key` and checked against the mark: it
 * must be the very file the job's last write left (review of K814: put
 * back to an older sealed copy meanwhile, it is refused, -EPROTO) - or the
 * file a write that reported an error left whole (K1457: the mark's
 * pending line, then taken as the mark). 0 and
 * the raw bytes, the records, how much is sealed and the seal there; or
 * -ENOENT (no file), -EEXIST (a file where the mark knows none) or the
 * read's or seal's error. */
static int open_marked(struct te_kovalen *k, const uint8_t key[TS_SEAL_KEY_SIZE],
                       char **raw, size_t *raw_size, char **records, size_t *records_size,
                       size_t *sealed_size, struct ts_seal *state)
{
    *raw = NULL;
    *records = NULL;
    int err = read_whole(k->journal_path, raw, raw_size);
    if (err < 0)
        return err;
    if (!k->mark->known) {
        err = -EEXIST;                  /* a file at a new job's number */
    } else {
        err = ts_seal_open(key, k->seal_scope, k->seal_id, *raw, *raw_size, records,
                           records_size, sealed_size, state);
        if (err == 0) {
            char line[TS_SEAL_LINE_SIZE];
            ts_seal_line(state, line);
            if (memcmp(line, k->mark->line, sizeof line) != 0 && k->mark->pending &&
                memcmp(line, k->mark->pending_line, sizeof line) == 0) {
                /* K1457: our last write reported an error, yet reached the
                 * disk whole: the file is the one we wrote - its mark now. */
                memcpy(k->mark->line, line, sizeof line);
            }
            k->mark->pending = false;   /* either way: the file's seal is known */
            if (memcmp(line, k->mark->line, sizeof line) != 0) {
                err = -EPROTO;
                ts_seal_wipe(state);
                free(*records);
                *records = NULL;
            }
        }
    }
    if (err < 0) {
        free(*raw);
        *raw = NULL;
    }
    return err;
}

/* Sealing (K814), before the first append to a journal that exists: the
 * seal so far is taken from the file - which must open with our key and
 * be the file the job's last write left (its mark), or nothing is
 * appended to it (-EPROTO; -EEXIST for a file at a new job's number) -
 * and what follows its last seal (a write a power cut cut short, or lines
 * someone added) is cut off first, so the next seal covers only what we
 * wrote. */
static int seal_resume(struct te_kovalen *k)
{
    char *raw, *records;
    size_t raw_size, records_size, sealed_size;
    int err = open_marked(k, k->seal_key, &raw, &raw_size, &records, &records_size,
                          &sealed_size, &k->seal);
    if (err == -ENOENT) {
        if (k->mark->known)
            return -EPROTO;             /* our journal gone: nothing to add to */
        ts_seal_init(&k->seal, k->seal_key, k->seal_scope, k->seal_id);  /* a new one */
        k->seal_ready = true;
        return 0;
    }
    if (err < 0)
        return err;
    free(records);
    if (sealed_size < raw_size)
        err = file_save_atomic(k->journal_path, raw, sealed_size);
    if (err == 0)
        k->seal_ready = true;
    else
        ts_seal_wipe(&k->seal);
    free(raw);
    return err;
}

static int write_all(int h, const char *data, size_t size)
{
    while (size > 0) {
        long n = file_write(h, data, size);
        if (n < 0)
            return (int)n;
        if (n == 0)
            return -EIO;
        data += n;
        size -= (size_t)n;
    }
    return 0;
}

/* A new program key, if the source has one now (asked at most every
 * TE_KEY_CHECK_MS): true and the key in `fresh`. */
static bool key_changed(struct te_kovalen *k, uint8_t fresh[TS_SEAL_KEY_SIZE])
{
    if (k->key_now == NULL)
        return false;
    uint64_t now = uptime_ms();
    if (k->key_checked_ms != 0 && now - k->key_checked_ms < TE_KEY_CHECK_MS)
        return false;
    k->key_checked_ms = now != 0 ? now : 1;
    if (k->key_now(fresh) < 0 || memcmp(fresh, k->seal_key, TS_SEAL_KEY_SIZE) == 0) {
        secure_zero(fresh, TS_SEAL_KEY_SIZE);
        return false;                   /* (none now: the one we have stays) */
    }
    return true;
}

/* K1457: does the journal file, opened with `key`, end with the seal
 * `line`? (A save that reported an error may stand all the same: read
 * back.) False when it can't be read or opened. */
static bool sealed_with(const struct te_kovalen *k, const uint8_t key[TS_SEAL_KEY_SIZE],
                        const char *line)
{
    char *raw, *records;
    size_t raw_size, records_size, sealed_size;
    if (read_whole(k->journal_path, &raw, &raw_size) < 0)
        return false;
    struct ts_seal state;
    bool same = false;
    if (ts_seal_open(key, k->seal_scope, k->seal_id, raw, raw_size, &records, &records_size,
                     &sealed_size, &state) == 0) {
        char at[TS_SEAL_LINE_SIZE];
        ts_seal_line(&state, at);
        same = sealed_size == raw_size && memcmp(at, line, sizeof at) == 0;
        ts_seal_wipe(&state);
        free(records);
    }
    free(raw);
    return same;
}

/* The journal as it stands, sealed afresh with the new key `fresh` (a
 * safe replace): the next start, with that key, opens it. Nothing there
 * yet: only the key changes. 0, or an error (the old key stays). */
static int reseal(struct te_kovalen *k, const uint8_t fresh[TS_SEAL_KEY_SIZE])
{
    char *raw, *records;
    size_t raw_size, records_size, sealed_size;
    struct ts_seal old;
    int err = open_marked(k, k->seal_key, &raw, &raw_size, &records, &records_size,
                          &sealed_size, &old);
    if (err == -ENOENT && !k->mark->known) {
        memcpy(k->seal_key, fresh, TS_SEAL_KEY_SIZE);
        k->seal_ready = false;          /* a new journal, with the new key */
        return 0;
    }
    if (err < 0)
        return err;
    ts_seal_wipe(&old);
    free(raw);
    struct ts_seal next;
    ts_seal_init(&next, fresh, k->seal_scope, k->seal_id);
    ts_seal_add(&next, records, records_size);
    char *buf = malloc(records_size + TS_SEAL_LINE_SIZE);
    if (buf == NULL) {
        free(records);
        ts_seal_wipe(&next);
        return -ENOMEM;
    }
    memcpy(buf, records, records_size);
    free(records);
    ts_seal_line(&next, buf + records_size);
    if (k->journal >= 0) {              /* the file is replaced: opened anew */
        handle_close(k->journal);
        k->journal = -1;
    }
    err = file_save_atomic(k->journal_path, buf, records_size + TS_SEAL_LINE_SIZE);
    if (err < 0 && sealed_with(k, fresh, buf + records_size))
        err = 0;                        /* K1457: it stands all the same */
    if (err == 0) {
        memcpy(k->mark->line, buf + records_size, TS_SEAL_LINE_SIZE);
        k->mark->pending = false;
        memcpy(k->seal_key, fresh, TS_SEAL_KEY_SIZE);
        k->seal = next;
        k->seal_ready = true;
    } else {
        k->seal_ready = false;          /* the old file stands: read it again */
    }
    ts_seal_wipe(&next);
    free(buf);
    return err;
}

static int kv_journal_write(void *ctx, const char *data, size_t size)
{
    struct te_kovalen *k = self_of(ctx);
    uint8_t fresh[TS_SEAL_KEY_SIZE];
    if (k->sealing && key_changed(k, fresh)) {
        (void)reseal(k, fresh);         /* (failed: tried again in a while) */
        secure_zero(fresh, sizeof fresh);
    }
    if (k->sealing && !k->seal_ready) {
        int err = seal_resume(k);
        if (err < 0)
            return err;
    }
    if (k->journal < 0) {
        k->journal = file_open(k->journal_path, FILE_WRITE | FILE_CREATE | FILE_APPEND |
                                                FILE_NOFOLLOW);
        if (k->journal < 0) {
            int err = k->journal;
            k->journal = -1;
            return err;
        }
    }
    if (!k->sealing)
        return write_all(k->journal, data, size);
    /* The records and their seal in one write: a power cut leaves both or
     * a piece that the reader drops (seal.h). */
    char *buf = malloc(size + TS_SEAL_LINE_SIZE);
    if (buf == NULL)
        return -ENOMEM;
    struct ts_seal next = k->seal;
    ts_seal_add(&next, data, size);
    memcpy(buf, data, size);
    ts_seal_line(&next, buf + size);
    int err = write_all(k->journal, buf, size + TS_SEAL_LINE_SIZE);
    if (err == 0) {
        k->seal = next;
        memcpy(k->mark->line, buf + size, TS_SEAL_LINE_SIZE);
        k->mark->known = true;
        k->mark->pending = false;
    } else {
        /* It may all be in the file all the same (K1457): that seal is
         * ours too at the next open. */
        memcpy(k->mark->pending_line, buf + size, TS_SEAL_LINE_SIZE);
        k->mark->pending = true;
    }
    free(buf);
    if (err != 0) {
        /* Part of it may be in the file: the next write starts over from
         * what the file holds (cut back to its last seal, or to this
         * write's own if it all arrived). */
        k->seal_ready = false;
        handle_close(k->journal);
        k->journal = -1;
    }
    ts_seal_wipe(&next);
    return err;
}

static int kv_journal_sync(void *ctx)
{
    struct te_kovalen *k = self_of(ctx);
    return k->journal < 0 ? 0 : file_sync(k->journal);
}

/* Safe saving (docs/SAFE_SAVING.md): the whole new journal, or the old;
 * sealed afresh (K814). */
static int kv_journal_replace(void *ctx, const char *data, size_t size)
{
    struct te_kovalen *k = self_of(ctx);
    if (k->journal >= 0) {
        handle_close(k->journal);
        k->journal = -1;
    }
    if (!k->sealing)
        return file_save_atomic(k->journal_path, data, size);
    uint8_t key[TS_SEAL_KEY_SIZE];
    if (key_changed(k, key)) {          /* all of it is written anew: the new key */
        memcpy(k->seal_key, key, sizeof key);
        secure_zero(key, sizeof key);
    }
    char *buf = malloc(size + TS_SEAL_LINE_SIZE);
    if (buf == NULL)
        return -ENOMEM;
    struct ts_seal fresh;
    ts_seal_init(&fresh, k->seal_key, k->seal_scope, k->seal_id);
    ts_seal_add(&fresh, data, size);
    memcpy(buf, data, size);
    ts_seal_line(&fresh, buf + size);
    int err = file_save_atomic(k->journal_path, buf, size + TS_SEAL_LINE_SIZE);
    if (err == 0) {
        memcpy(k->mark->line, buf + size, TS_SEAL_LINE_SIZE);
        k->mark->known = true;
        k->mark->pending = false;
    } else if (k->mark->known) {
        /* The new file may stand all the same (an error after its rename,
         * K1457): its seal is ours too at the next open. */
        memcpy(k->mark->pending_line, buf + size, TS_SEAL_LINE_SIZE);
        k->mark->pending = true;
    }
    free(buf);
    if (err == 0) {
        k->seal = fresh;
        k->seal_ready = true;
    } else {
        k->seal_ready = false;          /* the old file stands: read it again */
    }
    ts_seal_wipe(&fresh);
    return err;
}

/* ----------------------------------------------- time, threads, locks -- */

static uint64_t kv_now(void *ctx)
{
    (void)ctx;
    return uptime_ms();
}

static void kv_sleep(void *ctx, uint64_t ms)
{
    (void)ctx;
    sleep_ms(ms);
}

static int kv_thread_start(void *ctx, int (*fn)(void *), void *arg, void **thread)
{
    (void)ctx;
    thread_t t;
    int err = thread_create(&t, fn, arg);
    if (err < 0)
        return err;
    *thread = (void *)(intptr_t)t;
    return 0;
}

static int kv_thread_join(void *ctx, void *thread)
{
    (void)ctx;
    int code = 0;
    return thread_join((thread_t)(intptr_t)thread, &code);
}

static void kv_lock(void *ctx) { mutex_lock(&self_of(ctx)->lock); }
static void kv_unlock(void *ctx) { mutex_unlock(&self_of(ctx)->lock); }
static void kv_wait(void *ctx) { cond_wait(&self_of(ctx)->cond, &self_of(ctx)->lock); }
static void kv_wake_all(void *ctx) { cond_broadcast(&self_of(ctx)->cond); }

/* ------------------------------------------------------------- set up -- */

int te_kovalen_init(struct te_kovalen *k, const char *journal_path, const char *trash)
{
    memset(k, 0, sizeof *k);
    k->journal = -1;
    if (journal_path == NULL || journal_path[0] != '/' ||
        strlen(journal_path) >= sizeof k->journal_path)
        return -EINVAL;
    if (trash != NULL && strlen(trash) >= sizeof k->trash)
        return -ENAMETOOLONG;
    snprintf(k->journal_path, sizeof k->journal_path, "%s", journal_path);
    if (trash != NULL)
        snprintf(k->trash, sizeof k->trash, "%s", trash);
    k->fs = (struct te_fs){
        .ctx = k,
        .open_base = kv_open_base, .lstat = kv_lstat, .open_read = kv_open_read,
        .open_read_same = kv_open_read_same,
        .create = kv_create, .open_dir = kv_open_dir, .read_dir = kv_read_dir,
        .read = kv_read, .write = kv_write, .sync = kv_sync, .fstat = kv_fstat,
        .set_mtime = kv_set_mtime, .close = kv_close, .mkdir = kv_mkdir,
        .mkdir_private = kv_mkdir_private,
        .rename = kv_rename, .replace = kv_replace, .unlink = kv_unlink, .rmdir = kv_rmdir,
        .unlink_known = kv_unlink_known, .rename_known = kv_rename_known,
        .symlink = kv_symlink, .readlink = kv_readlink, .chmod = kv_chmod,
        .volume = kv_volume, .trash = trash != NULL ? kv_trash : NULL,
        .trash_note = trash != NULL ? kv_trash_note : NULL,
        .trash_unnote = trash != NULL ? kv_trash_unnote : NULL,
        .trash_tidy = trash != NULL ? kv_trash_tidy : NULL,
        .journal_write = kv_journal_write, .journal_sync = kv_journal_sync,
        .journal_replace = kv_journal_replace, .now_ms = kv_now, .sleep_ms = kv_sleep,
        .thread_start = kv_thread_start, .thread_join = kv_thread_join,
        .lock = kv_lock, .unlock = kv_unlock, .wait = kv_wait, .wake_all = kv_wake_all,
    };
    return 0;
}

int te_kovalen_seal(struct te_kovalen *k, const uint8_t key[TS_SEAL_KEY_SIZE], const char *scope,
                    uint64_t id, struct te_seal_mark *mark, te_key_source key_now)
{
    if (id == 0 || k->journal >= 0 || mark == NULL || scope == NULL ||
        strlen(scope) >= sizeof k->seal_scope)
        return -EINVAL;
    memcpy(k->seal_scope, scope, strlen(scope) + 1);
    k->mark = mark;
    k->key_now = key_now;
    k->key_checked_ms = 0;
    memcpy(k->seal_key, key, TS_SEAL_KEY_SIZE);
    k->seal_id = id;
    k->sealing = true;
    k->seal_ready = false;
    return 0;
}

/* The bases te_close left: te_close closes the handles, this the rest. */
void te_kovalen_free(struct te_kovalen *k)
{
    for (uint32_t i = 0; i < k->bases; i++)
        free(k->base[i].path);
    free(k->base);
    k->base = NULL;
    k->bases = k->base_capacity = 0;
    if (k->journal >= 0)
        handle_close(k->journal);
    k->journal = -1;
    ts_seal_wipe(&k->seal);
    secure_zero(k->seal_key, sizeof k->seal_key);
}
#endif
