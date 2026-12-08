/*
 * recover_cmds.c - getting files off a computer that doesn't start:
 * `recover SOURCE DEST` (root) copies a file or a whole folder tree onto
 * another disk, carefully; `du [PATH]` says how big folders are.
 *
 * recover, step by step:
 *
 *   1. Plan: walk SOURCE, count its files and bytes - and what DEST
 *      already holds from an earlier run. Refuse before copying anything
 *      when DEST is on the same disk as SOURCE (a disk being rescued is
 *      never written) or hasn't the room (rounded up to its clusters).
 *   2. Copy each file into NAME.part, hashing what is read (SHA-256);
 *      write it to the disk, read it back from the file system past the
 *      page cache and hash that; only when both hashes agree is it
 *      renamed to NAME. A file that can't be read - a bad sector, a
 *      Windows file in a form Kovalen can't read - is tried once more,
 *      then skipped, and the copy goes on.
 *   3. Again: a file already in DEST with the same size is compared byte
 *      for byte; when equal it is skipped. So running the same command
 *      after Ctrl+C, a full stick or a pulled cable continues where it
 *      stopped, and a half-written NAME.part is never mistaken for a
 *      copy.
 *   4. Report: what was copied, already there, skipped and why; the
 *      whole list is also written to DEST/recover-report.txt. The start
 *      and the end go into the security log.
 *
 * Files of 4 GiB or more can't be on FAT32: they are listed, not copied.
 * Dates and owners are not kept (FAT32 keeps no owners).
 *
 * Symbolic links are never followed inside SOURCE (a link to a folder
 * above would copy forever): each is made again in DEST, or - where DEST
 * can't hold links (FAT32, exFAT) - listed in the report, not copied.
 */
#include "shell/recover_cmds.h"
#include "shell/common.h"
#include "shell/users.h"
#include "fs/vfs.h"
#include "proc/cred.h"
#include "security/security.h"
#include "drivers/timer.h"
#include "mm/kheap.h"
#include "lib/sha256.h"
#include "lib/string.h"
#include "lib/format.h"
#include "lib/kprintf.h"
#include "lib/errno.h"

#define CHUNK          (64u * 1024)
#define DEPTH_MAX      32
#define REPORT_MAX     (64u * 1024)
#define SHOWN_FAILURES 20
#define FAT32_FILE_MAX 0xFFFFFFFFull
#define PROGRESS_MS    3000

struct job {
    bool     planning;
    /* The plan. */
    uint64_t files, bytes, folders, unreadable_folders;
    uint64_t need_bytes;            /* what still has to be written      */
    /* The copy. */
    uint64_t done_files, done_bytes, same_files, same_bytes;
    uint64_t failed, too_big, links;
    bool     stopped;
    int      fatal;                 /* DEST went wrong: stop everything  */
    /* DEST. */
    bool     dest_fat32;
    uint32_t block;
    /* Everything else. */
    uint64_t mark, started, last_progress;
    uint8_t *a, *b;
    char    *report;
    size_t   report_used;
    size_t   shown;
};

static const char *s_if(uint64_t n)
{
    return n == 1 ? "" : "s";
}

static void size_text(uint64_t bytes, char *out, size_t size)
{
    if (bytes < 1024)
        ksnprintf(out, size, "%lu B", (unsigned long)bytes);
    else if (bytes < 1024 * 1024)
        ksnprintf(out, size, "%lu KB", (unsigned long)((bytes + 1023) / 1024));
    else if (bytes < 1024ull * 1024 * 1024)
        ksnprintf(out, size, "%lu.%lu MB", (unsigned long)(bytes >> 20),
                  (unsigned long)((bytes & 0xFFFFF) * 10 >> 20));
    else
        ksnprintf(out, size, "%lu.%lu GB", (unsigned long)(bytes >> 30),
                  (unsigned long)((bytes & 0x3FFFFFFF) * 10 >> 30));
}

/* A line for the report (and the first few on the screen). */
static void note(struct job *j, const char *path, const char *why)
{
    if (j->shown < SHOWN_FAILURES)
        kprintf("  skipped %s: %s\n", path, why);
    else if (j->shown == SHOWN_FAILURES)
        kprintf("  ... (the rest are in recover-report.txt)\n");
    j->shown++;
    if (j->report == NULL)
        return;
    int n = ksnprintf(j->report + j->report_used, REPORT_MAX - j->report_used,
                      "skipped %s: %s\n", path, why);
    if (n > 0 && j->report_used + (size_t)n < REPORT_MAX)
        j->report_used += (size_t)n;
}

static bool interrupted(struct job *j)
{
    if (!j->stopped && shell_break_pressed(j->mark))
        j->stopped = true;
    return j->stopped || j->fatal != 0;
}

static void progress(struct job *j, bool force)
{
    uint64_t now = timer_uptime_ms();
    if (!force && now - j->last_progress < PROGRESS_MS)
        return;
    j->last_progress = now;
    char done[24], total[24], rate[24];
    uint64_t written = j->done_bytes + j->same_bytes;
    size_text(written, done, sizeof done);
    size_text(j->bytes, total, sizeof total);
    uint64_t ms = now - j->started;
    size_text(ms > 0 ? j->done_bytes * 1000 / ms : 0, rate, sizeof rate);
    unsigned percent = j->bytes > 0 ? (unsigned)(written * 100 / j->bytes) : 100;
    kprintf("  %3u%%  %s of %s  (%lu of %lu files)  %s/s\n", percent, done, total,
            (unsigned long)(j->done_files + j->same_files + j->failed + j->too_big),
            (unsigned long)j->files, rate);
}

static uint64_t rounded(uint64_t size, uint32_t block)
{
    return block == 0 ? size : (size + block - 1) / block * block;
}

/* Read, trying once more after an error (a disk may answer the second
 * time). */
static long read_at(struct vfs_file *f, uint64_t at, void *buffer, size_t size)
{
    long n = vfs_pread(f, at, buffer, size);
    if (n < 0)
        n = vfs_pread(f, at, buffer, size);
    return n;
}

/* Are the two files byte for byte the same? */
static bool same_contents(struct job *j, const char *from, const char *to, uint64_t size)
{
    struct vfs_file *x, *y;
    if (vfs_open(from, FILE_READ, &x) < 0)
        return false;
    if (vfs_open(to, FILE_READ, &y) < 0) {
        vfs_close(x);
        return false;
    }
    bool same = true;
    for (uint64_t at = 0; same && at < size && !interrupted(j); at += CHUNK) {
        size_t want = size - at < CHUNK ? (size_t)(size - at) : CHUNK;
        same = read_at(x, at, j->a, want) == (long)want &&
               vfs_pread_direct(y, at, j->b, want) == (long)want &&
               memcmp(j->a, j->b, want) == 0;
    }
    vfs_close(x);
    vfs_close(y);
    return same && !interrupted(j);
}

/* NAME.part, hashed both ways (-EPROTO: they differ), then NAME. 0, or why not (the caller
 * notes it); a DEST error that would fail every file sets j->fatal. */
static int copy_one(struct job *j, const char *from, const char *to, uint64_t size)
{
    char *part = kmalloc(FILE_PATH_MAX);
    if (part == NULL)
        return -ENOMEM;
    if ((size_t)ksnprintf(part, FILE_PATH_MAX, "%s.part", to) >= FILE_PATH_MAX) {
        kfree(part);
        return -ENAMETOOLONG;
    }
    struct vfs_file *in, *out;
    int err = vfs_open(from, FILE_READ, &in);
    if (err < 0) {
        kfree(part);
        return err;
    }
    err = vfs_open(part, FILE_WRITE | FILE_CREATE | FILE_TRUNCATE, &out);
    if (err < 0) {
        vfs_close(in);
        kfree(part);
        j->fatal = err == -EROFS || err == -ENOSPC || err == -EIO ? err : 0;
        return err;
    }
    struct sha256 hash;
    uint8_t read_hash[SHA256_SIZE], disk_hash[SHA256_SIZE];
    sha256_init(&hash);
    uint64_t at = 0;
    while (err == 0 && at < size) {
        if (interrupted(j)) {
            err = -EINTR;
            break;
        }
        size_t want = size - at < CHUNK ? (size_t)(size - at) : CHUNK;
        long n = read_at(in, at, j->a, want);
        if (n <= 0) {
            err = n < 0 ? (int)n : -EIO;            /* shorter than it said */
            break;
        }
        sha256_update(&hash, j->a, (size_t)n);
        long w = vfs_write(out, j->a, (size_t)n);
        if (w != n) {
            err = w < 0 ? (int)w : -ENOSPC;
            j->fatal = err == -ENOSPC || err == -EIO || err == -EROFS ? err : 0;
            break;
        }
        at += (uint64_t)n;
        j->done_bytes += (uint64_t)n;
        progress(j, false);
    }
    sha256_final(&hash, read_hash);
    vfs_close(in);
    vfs_close(out);
    /* On the disk, then read back from it. */
    if (err == 0 && (err = vfs_sync_path(part)) < 0)
        j->fatal = err;
    if (err == 0 && (err = vfs_open(part, FILE_READ, &out)) == 0) {
        sha256_init(&hash);
        for (uint64_t back = 0; err == 0 && back < size; back += CHUNK) {
            size_t want = size - back < CHUNK ? (size_t)(size - back) : CHUNK;
            long n = vfs_pread_direct(out, back, j->b, want);
            if (n != (long)want)
                err = n < 0 ? (int)n : -EIO;
            else
                sha256_update(&hash, j->b, want);
        }
        vfs_close(out);
        sha256_final(&hash, disk_hash);
        if (err == 0 && memcmp(read_hash, disk_hash, SHA256_SIZE) != 0)
            err = -EPROTO;
    }
    if (err == 0) {
        struct file_info old;
        if (vfs_stat(to, &old) == 0)
            err = vfs_unlink(to);                   /* an older, different copy */
        if (err == 0)
            err = vfs_rename(part, to);
    }
    if (err < 0)
        vfs_unlink(part);
    kfree(part);
    return err;
}

static const char *why_text(int err)
{
    switch (err) {
    case -EPROTO: return "the copy read back from the disk differs (not kept)";
    case -EIO:     return "the disk could not read it (tried twice)";
    case -EACCES:
    case -EPERM:   return "not allowed";
    case -ENOSYS:
    case -ENODATA: return "stored in a form Kovalen can't read";
    default:       return error_name(err);
    }
}

static void file(struct job *j, const char *from, const char *to, uint64_t size)
{
    if (j->planning) {
        j->files++;
        j->bytes += size;
        struct file_info there;
        bool kept = vfs_stat(to, &there) == 0 && there.type == FILE_TYPE_FILE &&
                    there.size == size;
        if (!kept && !(j->dest_fat32 && size > FAT32_FILE_MAX))
            j->need_bytes += rounded(size, j->block);
        return;
    }
    if (j->dest_fat32 && size > FAT32_FILE_MAX) {
        j->too_big++;
        note(j, from, "4 GiB or more: a FAT32 disk can't hold it (an exFAT one can)");
        return;
    }
    struct file_info there;
    if (vfs_stat(to, &there) == 0 && there.type == FILE_TYPE_FILE && there.size == size &&
        same_contents(j, from, to, size)) {
        j->same_files++;
        j->same_bytes += size;
        progress(j, false);
        return;
    }
    if (interrupted(j))
        return;
    uint64_t before = j->done_bytes;
    int err = copy_one(j, from, to, size);
    if (err == 0) {
        j->done_files++;
    } else if (err != -EINTR && j->fatal == 0) {
        j->done_bytes = before;
        j->failed++;
        note(j, from, why_text(err));
    } else {
        j->done_bytes = before;
    }
}

/* A symbolic link: the same link in DEST, never what it points to. */
static void link_one(struct job *j, const char *from, const char *to)
{
    char *target = kmalloc(FILE_PATH_MAX), *why = kmalloc(FILE_PATH_MAX + 64);
    if (target == NULL || why == NULL) {
        kfree(target);
        kfree(why);
        j->links++;
        note(j, from, "a symbolic link: out of memory");
        return;
    }
    int err = vfs_readlink(from, target);
    if (err >= 0) {
        struct file_info there;
        err = vfs_lstat(to, &there) == 0 ? (there.type == FILE_TYPE_LINK ? 0 : -EEXIST)
                                         : vfs_symlink(target, to);
    }
    if (err < 0) {
        j->links++;
        if (err == -EPERM)
            ksnprintf(why, FILE_PATH_MAX + 64, "a symbolic link (to %s): this disk can't "
                      "hold links", target);
        else
            ksnprintf(why, FILE_PATH_MAX + 64, "a symbolic link: %s", error_name(err));
        note(j, from, why);
    }
    kfree(target);
    kfree(why);
}

static void tree(struct job *j, const char *from, const char *to, int depth)
{
    if (depth > DEPTH_MAX) {
        note(j, from, "folders nested too deep");
        return;
    }
    if (!j->planning) {
        int err = vfs_mkdir(to);
        if (err < 0 && err != -EEXIST) {
            j->fatal = err;
            shell_fail("recover", "make", to, err);
            return;
        }
    } else {
        j->folders++;
    }
    struct vfs_file *dir;
    if (vfs_open(from, FILE_READ | FILE_DIRECTORY, &dir) < 0) {
        if (j->planning)
            j->unreadable_folders++;
        else
            note(j, from, "the folder could not be opened");
        return;
    }
    struct file_entry *e = kmalloc(sizeof *e);
    char *src = kmalloc(FILE_PATH_MAX), *dst = kmalloc(FILE_PATH_MAX);
    while (e != NULL && src != NULL && dst != NULL && !interrupted(j) &&
           vfs_readdir(dir, e) == 1) {
        if (strcmp(e->name, ".") == 0 || strcmp(e->name, "..") == 0)
            continue;
        if ((size_t)ksnprintf(src, FILE_PATH_MAX, "%s/%s", from, e->name) >= FILE_PATH_MAX ||
            (size_t)ksnprintf(dst, FILE_PATH_MAX, "%s/%s", to, e->name) >= FILE_PATH_MAX) {
            if (!j->planning)
                note(j, from, "a name in it makes the path too long");
            continue;
        }
        if (e->type == FILE_TYPE_DIR) {
            tree(j, src, dst, depth + 1);
        } else if (e->type == FILE_TYPE_LINK) {
            if (!j->planning)
                link_one(j, src, dst);
        } else if (e->type == FILE_TYPE_FILE) {
            struct file_info info;
            if (vfs_stat(src, &info) == 0)
                file(j, src, dst, info.size);
            else if (!j->planning)
                note(j, src, "could not be read");
        }
    }
    kfree(e);
    kfree(src);
    kfree(dst);
    vfs_close(dir);
}

/* "usb0p1" -> "usb0": the disk a volume is on. */
static void disk_of(const char *device, char *out, size_t size)
{
    strlcpy(out, device, size);
    size_t n = strlen(out);
    size_t i = n;
    while (i > 0 && out[i - 1] >= '0' && out[i - 1] <= '9')
        i--;
    if (i < n && i >= 2 && out[i - 1] == 'p' && out[i - 2] >= '0' && out[i - 2] <= '9')
        out[i - 1] = '\0';
}

static const char *last_name(const char *path)
{
    const char *name = path;
    for (const char *p = path; *p; p++)
        if (*p == '/' && p[1] != '\0')
            name = p + 1;
    return name;
}

static void save_report(struct job *j, const char *dest_root)
{
    if (j->report_used == 0)
        return;
    char path[FILE_PATH_MAX];
    ksnprintf(path, sizeof path, "%s/recover-report.txt", dest_root);
    struct vfs_file *f;
    if (vfs_open(path, FILE_WRITE | FILE_CREATE | FILE_TRUNCATE, &f) == 0) {
        vfs_write(f, j->report, j->report_used);
        vfs_close(f);
        vfs_sync_path(path);
    }
}

void cmd_recover(const char *args)
{
    char line[SHELL_LINE_MAX];
    const char *words[4];
    strlcpy(line, args != NULL ? args : "", sizeof line);
    int count = shell_split(line, words, 4);
    if (count != 2) {
        kprintf("Usage: recover SOURCE DEST    copy a file or a folder (and all in it) into\n"
                "                              the folder DEST on another disk, checking each\n"
                "                              copy; run it again to continue\n");
        return;
    }
    if (!shell_is_root()) {
        kprintf("recover: only root recovers files ('sudo recover ...')\n");
        return;
    }
    char *from = kmalloc(FILE_PATH_MAX), *into = kmalloc(FILE_PATH_MAX),
         *to = kmalloc(FILE_PATH_MAX);
    struct job *j = kzalloc(sizeof *j);
    if (from == NULL || into == NULL || to == NULL || j == NULL)
        goto out;
    struct file_info src_info, dst_info;
    int err;
    if ((err = shell_path(words[0], from)) < 0) {
        kprintf("recover: %s: %s\n", words[0], error_name(err));
        goto out;
    }
    if ((err = vfs_stat(from, &src_info)) < 0) {
        shell_fail("recover", "read", from, err);
        goto out;
    }
    if ((err = shell_path(words[1], into)) < 0 || (err = vfs_stat(into, &dst_info)) < 0 ||
        dst_info.type != FILE_TYPE_DIR) {
        kprintf("recover: %s is not a folder (mount the disk to copy onto first)\n", words[1]);
        goto out;
    }
    struct fs_info src_fs, dst_fs;
    if (vfs_statfs(from, &src_fs) < 0 || vfs_statfs(into, &dst_fs) < 0) {
        kprintf("recover: can't tell which disks these are on\n");
        goto out;
    }
    char src_disk[16], dst_disk[16];
    disk_of(src_fs.device, src_disk, sizeof src_disk);
    disk_of(dst_fs.device, dst_disk, sizeof dst_disk);
    if (dst_fs.read_only) {
        kprintf("recover: %s is read-only (a USB stick needs the boot menu entry \"rescue "
                "console, writing to USB disks\")\n", into);
        goto out;
    }
    if (src_disk[0] != '\0' && strcmp(src_disk, dst_disk) == 0) {
        kprintf("recover: %s and %s are both on %s: a disk being rescued is never written; "
                "copy onto another disk\n", from, into, src_disk);
        goto out;
    }
    const char *name = strcmp(from, "/") == 0 ? "root" : last_name(from);
    if ((size_t)ksnprintf(to, FILE_PATH_MAX, "%s%s%s", into,
                          strcmp(into, "/") == 0 ? "" : "/", name) >= FILE_PATH_MAX) {
        kprintf("recover: the path is too long\n");
        goto out;
    }
    j->dest_fat32 = strcmp(dst_fs.type, "fat32") == 0;
    j->block = dst_fs.block_size;
    j->a = kmalloc(CHUNK);
    j->b = kmalloc(CHUNK);
    j->report = kmalloc(REPORT_MAX);
    if (j->a == NULL || j->b == NULL) {
        kprintf("recover: out of memory\n");
        goto out;
    }
    j->mark = shell_break_mark();

    /* 1. The plan. */
    kprintf("Looking at %s ...\n", from);
    j->planning = true;
    if (src_info.type == FILE_TYPE_DIR)
        tree(j, from, to, 0);
    else
        file(j, from, to, src_info.size);
    j->planning = false;
    if (j->stopped) {
        kprintf("Stopped; nothing was copied.\n");
        goto out;
    }
    char total[24], need[24], free_text[24];
    size_text(j->bytes, total, sizeof total);
    size_text(j->need_bytes, need, sizeof need);
    size_text(dst_fs.free_bytes, free_text, sizeof free_text);
    kprintf("%lu file%s in %lu folder%s, %s; to write: %s; free on %s: %s\n",
            (unsigned long)j->files, s_if(j->files), (unsigned long)j->folders,
            s_if(j->folders), total, need,
            dst_disk[0] ? dst_disk : into, free_text);
    if (j->unreadable_folders > 0)
        kprintf("(%lu folders could not be opened; they are listed at the end)\n",
                (unsigned long)j->unreadable_folders);
    if (j->need_bytes > dst_fs.free_bytes) {
        size_text(j->need_bytes - dst_fs.free_bytes, need, sizeof need);
        kprintf("recover: not enough room on %s: %s more is needed. Nothing was copied;\n"
                "copy a smaller folder, or onto a bigger disk.\n", into, need);
        goto out;
    }

    /* 2. The copy. */
    struct cred me = cred_current();
    security_event(SECURITY_EVENT_RECOVERY, me.uid, 0, from, "recover %s -> %s: started", from,
                   into);
    kprintf("Copying into %s (Ctrl+C stops; the same command continues)\n", to);
    j->started = j->last_progress = timer_uptime_ms();
    if (src_info.type == FILE_TYPE_DIR)
        tree(j, from, to, 0);
    else
        file(j, from, to, src_info.size);
    vfs_sync_path(into);
    progress(j, true);

    /* 3. What happened. */
    char done[24], same[24];
    size_text(j->done_bytes, done, sizeof done);
    size_text(j->same_bytes, same, sizeof same);
    kprintf("%s: %lu file%s copied and checked (%s), %lu already there (%s), %lu skipped",
            j->fatal ? "Stopped" : j->stopped ? "Stopped by Ctrl+C" : "Done",
            (unsigned long)j->done_files, s_if(j->done_files), done, (unsigned long)j->same_files, same,
            (unsigned long)(j->failed + j->too_big + j->links));
    if (j->too_big > 0)
        kprintf(" (%lu too big for FAT32)", (unsigned long)j->too_big);
    if (j->links > 0)
        kprintf(" (%lu symbolic link%s)", (unsigned long)j->links, s_if(j->links));
    kprintf(".\n");
    if (j->fatal)
        kprintf("The disk being written to failed: %s. Free some room or use another disk, "
                "then run the same command again.\n", error_name(j->fatal));
    else if (j->stopped)
        kprintf("Run the same command again to continue.\n");
    if (j->failed + j->too_big + j->links > 0) {
        save_report(j, into);
        kprintf("The list of skipped files: %s/recover-report.txt\n",
                strcmp(into, "/") == 0 ? "" : into);
    }
    security_event(SECURITY_EVENT_RECOVERY, me.uid, 0, from,
                   "recover %s -> %s: %lu copied, %lu already there, %lu skipped%s", from, into,
                   (unsigned long)j->done_files, (unsigned long)j->same_files,
                   (unsigned long)(j->failed + j->too_big + j->links),
                   j->fatal || j->stopped ? " (stopped)" : "");
out:
    if (j != NULL) {
        kfree(j->a);
        kfree(j->b);
        kfree(j->report);
    }
    kfree(j);
    kfree(from);
    kfree(into);
    kfree(to);
}

/* ------------------------------------------------------------------ du -- */

/* Bytes in the tree under `path` (what may be read of it). Symbolic links
 * are not followed (nor counted): a link to a folder above would count it
 * forever, and what a link points to is counted where it is. */
static uint64_t tree_bytes(const char *path, int depth, uint64_t mark, uint64_t *files,
                           bool *stopped)
{
    if (depth > DEPTH_MAX || *stopped)
        return 0;
    struct vfs_file *dir;
    if (vfs_open(path, FILE_READ | FILE_DIRECTORY, &dir) < 0)
        return 0;
    uint64_t total = 0;
    struct file_entry *e = kmalloc(sizeof *e);
    char *child = kmalloc(FILE_PATH_MAX);
    while (e != NULL && child != NULL && vfs_readdir(dir, e) == 1) {
        if (shell_break_pressed(mark)) {
            *stopped = true;
            break;
        }
        if (strcmp(e->name, ".") == 0 || strcmp(e->name, "..") == 0)
            continue;
        if ((size_t)ksnprintf(child, FILE_PATH_MAX, "%s/%s", strcmp(path, "/") == 0 ? "" : path,
                              e->name) >= FILE_PATH_MAX)
            continue;
        if (e->type == FILE_TYPE_DIR) {
            total += tree_bytes(child, depth + 1, mark, files, stopped);
        } else if (e->type == FILE_TYPE_FILE) {
            struct file_info info;
            if (vfs_lstat(child, &info) == 0 && info.type == FILE_TYPE_FILE) {
                total += info.size;
                (*files)++;
            }
        }
    }
    kfree(e);
    kfree(child);
    vfs_close(dir);
    return total;
}

void cmd_du(const char *args)
{
    char line[SHELL_LINE_MAX];
    const char *words[2];
    strlcpy(line, args != NULL ? args : "", sizeof line);
    int count = shell_split(line, words, 2);
    if (count > 1 || count < 0) {
        kprintf("Usage: du [FOLDER]    how big each folder in it is\n");
        return;
    }
    char *path = kmalloc(FILE_PATH_MAX), *child = kmalloc(FILE_PATH_MAX);
    struct file_entry *e = kmalloc(sizeof *e);
    struct vfs_file *dir = NULL;
    if (path == NULL || child == NULL || e == NULL)
        goto out;
    int err = shell_path(count == 1 ? words[0] : ".", path);
    if (err < 0) {
        kprintf("du: %s: %s\n", count == 1 ? words[0] : ".", error_name(err));
        goto out;
    }
    err = vfs_open(path, FILE_READ | FILE_DIRECTORY, &dir);
    if (err < 0) {
        shell_fail("du", "measure", path, err);
        goto out;
    }
    uint64_t mark = shell_break_mark(), total = 0, files = 0, loose = 0, entries = 0;
    bool stopped = false;
    while (!stopped && vfs_readdir(dir, e) == 1) {
        if (strcmp(e->name, ".") == 0 || strcmp(e->name, "..") == 0)
            continue;
        entries++;
        if ((size_t)ksnprintf(child, FILE_PATH_MAX, "%s/%s", strcmp(path, "/") == 0 ? "" : path,
                              e->name) >= FILE_PATH_MAX)
            continue;
        if (e->type == FILE_TYPE_DIR) {
            uint64_t n = 0;
            uint64_t bytes = tree_bytes(child, 1, mark, &n, &stopped);
            char text[24];
            size_text(bytes, text, sizeof text);
            kprintf("%10s  %6lu files  %s/\n", text, (unsigned long)n, e->name);
            total += bytes;
            files += n;
        } else if (e->type == FILE_TYPE_FILE) {
            struct file_info info;
            if (vfs_lstat(child, &info) == 0 && info.type == FILE_TYPE_FILE) {
                loose += info.size;
                files++;
            }
        }
    }
    total += loose;
    char text[24];
    if (entries == 0) {
        kprintf("The folder %s is empty.\n", path);
        goto out;
    }
    if (loose > 0) {
        size_text(loose, text, sizeof text);
        kprintf("%10s  (the files directly in %s)\n", text, path);
    }
    size_text(total, text, sizeof text);
    kprintf("%10s  %6lu files  in all%s\n", text, (unsigned long)files,
            stopped ? " (stopped by Ctrl+C: not all counted)" : "");
out:
    if (dir != NULL)
        vfs_close(dir);
    kfree(path);
    kfree(child);
    kfree(e);
}
