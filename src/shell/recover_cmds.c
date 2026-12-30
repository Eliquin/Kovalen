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
 *      A walk that could not see everything - a folder that can't be
 *      opened or read to its end, a path too long, folders nested too
 *      deep, too little memory - stops here too, saying what was missed:
 *      `recover --partial SOURCE DEST` copies what can be seen anyway.
 *   2. Copy each file into NAME.part, hashing what is read (SHA-256);
 *      write it to the disk, read it back from the file system past the
 *      page cache and hash that; only when both hashes agree is it
 *      renamed to NAME. An older NAME is moved aside to NAME.old first
 *      and only deleted once the new one is in place (if that fails, it
 *      is put back). A file that can't be read - a bad sector, a Windows
 *      file in a form Kovalen can't read - is tried once more, then
 *      skipped, and the copy goes on.
 *   3. Again: a file already in DEST with the same size is compared byte
 *      for byte; when equal it is skipped. So running the same command
 *      after Ctrl+C, a full stick or a pulled cable continues where it
 *      stopped, and a half-written NAME.part is never mistaken for a
 *      copy. The plan counts room for one such file being copied again
 *      (the biggest), since a different one is replaced only after the
 *      new copy is checked.
 *   4. Report: what was copied, already there, skipped and why, and
 *      whether all of SOURCE could be listed; the list is also written to
 *      DEST/recover-report.txt (and said so only once it is on the disk).
 *      The start and the end go into the security log.
 *
 * Before each file both sides are looked at again: a SOURCE or DEST that
 * was unmounted or pulled out stops the copy ("Source disappeared",
 * "Destination failure") - never a silent copy into the empty folder a
 * volume was mounted on.
 *
 * Files of 4 GiB or more can't be on FAT32: they are listed, not copied.
 * Dates and owners are not kept (FAT32 keeps no owners).
 *
 * Symbolic links are never followed inside SOURCE (a link to a folder
 * above would copy forever): each is made again in DEST, or - where DEST
 * can't hold links (FAT32, exFAT) - listed in the report, not copied. A
 * link already in DEST that points elsewhere is replaced, the same way as
 * a file (NAME.part, then put in place; the older one kept if that
 * fails), and listed; anything else with its name is left alone.
 */
#include "shell/recover_cmds.h"
#include "shell/common.h"
#include "shell/users.h"
#include "fs/vfs.h"
#include "block/block.h"
#include "proc/cred.h"
#include "security/security.h"
#include "drivers/timer.h"
#include "mm/kheap.h"
#include "lib/sha256.h"
#include "lib/string.h"
#include "lib/format.h"
#include "lib/kprintf.h"
#include "lib/errno.h"
#include "shell/power.h"

#define CHUNK          (64u * 1024)
#define DEPTH_MAX      32
#define REPORT_MAX     (64u * 1024)
#define SHOWN_FAILURES 20
#define FAT32_FILE_MAX 0xFFFFFFFFull
#define PROGRESS_MS    3000

/* What a walk of the source could not see (planning or copying). */
struct unseen {
    uint64_t unopened;              /* folders that could not be opened  */
    uint64_t cut_short;             /* folders whose listing failed midway */
    uint64_t too_long;              /* names that make a path too long   */
    uint64_t too_deep;              /* folders nested deeper than DEPTH_MAX */
    uint64_t no_memory;             /* folders not looked into: no memory */
    uint64_t unknown;               /* entries that could not be looked at */
};

static uint64_t unseen_total(const struct unseen *u)
{
    return u->unopened + u->cut_short + u->too_long + u->too_deep + u->no_memory + u->unknown;
}

/* A volume: is it still the same one? The device's plug number tells
 * another stick under the same name (and of the same size) apart; the
 * volume serial another volume put on the same stick. */
struct volume_id {
    char     type[16], device[16];
    uint64_t total;
    uint64_t plug;                  /* 0: a volume in memory             */
    uint32_t serial;                /* 0: none (FAT, exFAT, NTFS have one) */
};

struct job {
    bool     planning;
    bool     partial;               /* --partial: copy what can be seen  */
    /* The plan. */
    uint64_t files, bytes, folders;
    uint64_t need_bytes;            /* what still has to be written      */
    uint64_t stage_bytes;           /* + the biggest same-sized file that
                                     * may have to be copied again       */
    struct unseen plan_unseen;
    /* The copy. */
    uint64_t done_files, done_bytes, same_files, same_bytes;
    uint64_t failed, too_big, links;
    uint64_t relinked;              /* links in DEST that pointed elsewhere */
    struct unseen unseen;
    bool     stopped;
    bool     shutdown;              /* stopped: the computer shuts down  */
    bool     source_gone;
    int      fatal;                 /* DEST went wrong: stop everything  */
    /* SOURCE and DEST. */
    const char *from_root, *into;
    struct volume_id source, dest;
    bool     dest_fat32;
    uint32_t block;
    /* Everything else. */
    uint64_t mark, started, last_progress;
    uint8_t *a, *b;
    char    *report;
    size_t   report_used;
    bool     report_full;           /* lines were left out of the report */
    size_t   shown;
};

/* Tests only (recover_test_faults). */
static struct recover_faults faults;
static unsigned allocations;
static size_t report_used_most;         /* the most a report ever held      */

void recover_test_faults(const struct recover_faults *f)
{
    if (f != NULL)
        faults = *f;
    else
        memset(&faults, 0, sizeof faults);
    allocations = 0;
    report_used_most = 0;
}

size_t recover_test_report_used(void)
{
    return report_used_most;
}

/* The walk's allocations, which a test can make fail. */
static void *walk_alloc(size_t size)
{
    allocations++;
    if (faults.fail_allocation != 0 && allocations == faults.fail_allocation)
        return NULL;
    return kmalloc(size);
}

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

/* What a line may never take: room for the report's last line (and its
 * '\0'), "the report is full". */
#define REPORT_LAST 80

static void report_used_seen(const struct job *j)
{
    if (j->report_used > report_used_most)
        report_used_most = j->report_used;
}

static void report_line(struct job *j, const char *format, const char *a, const char *b)
{
    if (j->report == NULL || j->report_full)
        return;
    size_t room = j->report_used < REPORT_MAX ? REPORT_MAX - j->report_used : 0;
    if (room <= REPORT_LAST) {
        j->report_full = true;
        return;
    }
    /* Never written past what a line may take: a line that doesn't fit
     * is cut there, left out (report_used not moved), and the last line
     * takes its place. */
    size_t n = ksnprintf(j->report + j->report_used, room - REPORT_LAST, format, a, b);
    if (n > 0 && n < room - REPORT_LAST)
        j->report_used += n;
    else
        j->report_full = true;
    report_used_seen(j);
}

/* A line for the report (and the first few on the screen). While
 * planning: what the walk could not see. */
static void note(struct job *j, const char *path, const char *why)
{
    const char *verb = j->planning ? "can't list" : "skipped";
    if (j->shown < SHOWN_FAILURES)
        kprintf("  %s %s: %s\n", verb, path, why);
    else if (j->shown == SHOWN_FAILURES)
        kprintf("  ... (more; %s)\n", j->planning ? "the counts below are complete"
                                                  : "the rest are in recover-report.txt");
    j->shown++;
    if (!j->planning)
        report_line(j, "skipped %s: %s\n", path, why);
}

/* (A volume in memory - /tmp - grows and shrinks: only a disk's size says
 * which volume it is.) */
static bool same_volume(const struct volume_id *a, const struct volume_id *b)
{
    return strcmp(a->type, b->type) == 0 && strcmp(a->device, b->device) == 0 &&
           a->plug == b->plug && a->serial == b->serial &&
           (a->device[0] == '\0' || a->total == b->total);
}

static bool identify(const char *path, struct volume_id *out)
{
    struct fs_info info;
    if (vfs_statfs(path, &info) < 0)
        return false;
    if (vfs_volume_plug(path, &out->plug) < 0 || vfs_volume_serial(path, &out->serial) < 0)
        return false;
    strlcpy(out->type, info.type, sizeof out->type);
    strlcpy(out->device, info.device, sizeof out->device);
    out->total = info.total_bytes;
    return true;
}

/* Is SOURCE (DEST) still there, the same volume as at the start? A volume
 * unmounted leaves the empty folder it was mounted on: another volume. */
static bool still_there(const char *path, const struct volume_id *was)
{
    struct volume_id now;
    return identify(path, &now) && same_volume(&now, was);
}

static bool interrupted(struct job *j)
{
    if (!j->stopped && shell_break_pressed(j->mark))
        j->stopped = true;
    /* A shutdown from elsewhere: stop at the next step, so the disks can
     * be switched off cleanly (audit 13). */
    if (!j->stopped && power_shutting_down())
        j->stopped = j->shutdown = true;
    return j->stopped || j->fatal != 0 || j->source_gone;
}

/* Was the disk of a volume pulled out? (It stays mounted, its reads
 * failing, until no file is open there.) A device of that name with
 * another plug number is another stick put in its place. */
static bool disk_gone(const struct volume_id *v)
{
    if (v->device[0] == '\0')
        return false;
    struct block_device *dev = block_get(v->device);
    bool gone = dev == NULL || dev->unregistered || dev->plug != v->plug ||
                (dev->parent != NULL ? dev->parent : dev)->detached;
    block_put(dev);
    return gone;
}

/* Before each file, and after something failed: is a whole side gone? */
static bool sides_gone(struct job *j)
{
    if (!j->source_gone && (disk_gone(&j->source) || !still_there(j->from_root, &j->source)))
        j->source_gone = true;
    if (!j->planning && j->fatal == 0 &&
        (disk_gone(&j->dest) || !still_there(j->into, &j->dest)))
        j->fatal = -ENODEV;
    return j->source_gone || j->fatal != 0;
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
    if (percent > 100)
        percent = 100;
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

/* An error writing DEST that every file would get: stop everything. */
static bool dest_error(int err)
{
    return err == -EROFS || err == -ENOSPC || err == -EIO || err == -ENODEV;
}

/* NAME.part (checked) in place of NAME: an older NAME is moved to
 * NAME.old first, deleted only once NAME is the new copy and on the disk,
 * and put back if the rename fails - so a failed replacement never loses
 * the older copy (if only the sync fails, both stay: NAME and NAME.old).
 * `kind`: what an older NAME may be (a file for a file, a link for a
 * link); anything else there is never touched (-EEXIST). */
static int put_in_place(const char *part, const char *to, uint32_t kind)
{
    struct file_info old;
    if (vfs_lstat(to, &old) < 0)
        return vfs_rename(part, to);
    if (old.type != kind)
        return -EEXIST;
    char *aside = kmalloc(FILE_PATH_MAX);
    if (aside == NULL)
        return -ENOMEM;
    int err = (size_t)ksnprintf(aside, FILE_PATH_MAX, "%s.old", to) >= FILE_PATH_MAX
              ? -ENAMETOOLONG : 0;
    struct file_info stale;
    if (err == 0 && vfs_lstat(aside, &stale) == 0 && stale.type == kind)
        vfs_unlink(aside);                  /* left by a run stopped right here */
    if (err == 0)
        err = vfs_rename(to, aside);
    if (err == 0) {
        err = faults.replace_error != 0 ? faults.replace_error : vfs_rename(part, to);
        if (err < 0) {
            vfs_rename(aside, to);          /* the older copy back */
        } else {
            /* The new name on the disk before the older copy's space is
             * given back (FAT frees clusters in a sector written before
             * the directory's); only when a copy is replaced, so rarely.
             * If that sync fails, the new copy stays in place (its name
             * already taken: the older one can't go back) and the older
             * one stays as NAME.old; the error is the caller's to say. */
            err = faults.sync_error != 0 ? faults.sync_error : vfs_sync_path(to);
            if (err == 0)
                vfs_unlink(aside);
        }
    }
    kfree(aside);
    return err;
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
        if (dest_error(err))
            j->fatal = err;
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
            if (dest_error(err))
                j->fatal = err;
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
    if (err == 0 && (err = put_in_place(part, to, FILE_TYPE_FILE)) < 0 && dest_error(err))
        j->fatal = err;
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
    case -EEXIST:  return "something that isn't a file has its name in the destination";
    case -ENAMETOOLONG: return "its path in the destination is too long";
    default:       return error_name(err);
    }
}

static void file(struct job *j, const char *from, const char *to, uint64_t size)
{
    if (j->planning) {
        j->files++;
        j->bytes += size;
        if (j->dest_fat32 && size > FAT32_FILE_MAX)
            return;
        struct file_info there;
        bool same_size = vfs_stat(to, &there) == 0 && there.type == FILE_TYPE_FILE &&
                         there.size == size;
        /* A same-sized copy is compared when copying; if it differs, the
         * new one is written next to it before the old one goes. */
        if (!same_size)
            j->need_bytes += rounded(size, j->block);
        else if (rounded(size, j->block) > j->stage_bytes)
            j->stage_bytes = rounded(size, j->block);
        return;
    }
    if (j->dest_fat32 && size > FAT32_FILE_MAX) {
        j->too_big++;
        note(j, from, "4 GiB or more: a FAT32 disk can't hold it (an exFAT one can)");
        return;
    }
    if (faults.before_file != NULL)
        faults.before_file(from);
    /* Both sides still the ones the copy started with? */
    if (sides_gone(j))
        return;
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
        return;
    }
    j->done_bytes = before;
    if (err == -EINTR || j->fatal != 0)
        return;
    if (sides_gone(j))                      /* not this file's fault */
        return;
    j->failed++;
    note(j, from, why_text(err));
}

/* A link in DEST that points elsewhere: the new one is made as NAME.part,
 * then put in its place (the older one kept if that fails). */
static int relink(const char *target, const char *to, char *part)
{
    if ((size_t)ksnprintf(part, FILE_PATH_MAX, "%s.part", to) >= FILE_PATH_MAX)
        return -ENAMETOOLONG;
    struct file_info stale;
    if (vfs_lstat(part, &stale) == 0) {
        if (stale.type != FILE_TYPE_LINK)
            return -EEXIST;
        vfs_unlink(part);                   /* left by a run stopped right here */
    }
    int err = faults.relink_error != 0 ? faults.relink_error : vfs_symlink(target, part);
    if (err == 0 && (err = put_in_place(part, to, FILE_TYPE_LINK)) < 0)
        vfs_unlink(part);
    return err;
}

/* A symbolic link: the same link in DEST, never what it points to. One
 * there already pointing elsewhere is replaced (and listed). */
static void link_one(struct job *j, const char *from, const char *to)
{
    char *target = kmalloc(FILE_PATH_MAX), *old = kmalloc(FILE_PATH_MAX),
         *why = kmalloc(FILE_PATH_MAX * 2 + 64);
    if (target == NULL || old == NULL || why == NULL) {
        kfree(target);
        kfree(old);
        kfree(why);
        j->links++;
        note(j, from, "a symbolic link: out of memory");
        return;
    }
    bool replaced = false;
    int err = vfs_readlink(from, target);
    if (err >= 0) {
        err = 0;
        struct file_info there;
        if (vfs_lstat(to, &there) < 0) {
            err = vfs_symlink(target, to);
        } else if (there.type != FILE_TYPE_LINK) {
            err = -EEXIST;
        } else {
            if (vfs_readlink(to, old) < 0)
                strlcpy(old, "(a target that can't be read)", FILE_PATH_MAX);
            else if (strcmp(old, target) == 0)
                goto out;                   /* the same link: already there */
            if ((err = relink(target, to, why)) == 0)
                replaced = true;
        }
    }
    if (replaced) {
        j->relinked++;
        ksnprintf(why, FILE_PATH_MAX * 2 + 64, "pointed to %s, now to %s (as in the source)",
                  old, target);
        if (j->shown < SHOWN_FAILURES)
            kprintf("  replaced the link %s: %s\n", to, why);
        j->shown++;
        report_line(j, "replaced the link %s: %s\n", to, why);
    } else if (err < 0) {
        j->links++;
        if (err == -EPERM)
            ksnprintf(why, FILE_PATH_MAX * 2 + 64, "a symbolic link (to %s): this disk can't "
                      "hold links", target);
        else if (err == -EEXIST)
            ksnprintf(why, FILE_PATH_MAX * 2 + 64, "a symbolic link (to %s): something that "
                      "isn't a link has its name in the destination (left as it is)", target);
        else
            ksnprintf(why, FILE_PATH_MAX * 2 + 64, "a symbolic link (to %s): %s", target,
                      error_name(err));
        note(j, from, why);
    }
out:
    kfree(target);
    kfree(old);
    kfree(why);
}

static struct unseen *unseen_of(struct job *j)
{
    return j->planning ? &j->plan_unseen : &j->unseen;
}

static void tree(struct job *j, const char *from, const char *to, int depth)
{
    struct unseen *u = unseen_of(j);
    if (depth > DEPTH_MAX) {
        u->too_deep++;
        note(j, from, "folders nested too deep: not looked into");
        return;
    }
    if (!j->planning) {
        if (sides_gone(j))
            return;
        int err = vfs_mkdir(to);
        if (err < 0 && err != -EEXIST) {
            j->fatal = err;
            shell_fail("recover", "make", to, err);
            return;
        }
    } else {
        j->folders++;
        struct file_info there;
        if (vfs_stat(to, &there) < 0)
            j->need_bytes += rounded(1, j->block);     /* a new folder takes a cluster */
    }
    struct vfs_file *dir;
    int err = vfs_open(from, FILE_READ | FILE_DIRECTORY, &dir);
    if (err < 0) {
        if (sides_gone(j))
            return;
        u->unopened++;
        note(j, from, err == -EIO ? "the folder could not be read (a disk error)"
                                  : "the folder could not be opened");
        return;
    }
    struct file_entry *e = walk_alloc(sizeof *e);
    char *src = walk_alloc(FILE_PATH_MAX), *dst = walk_alloc(FILE_PATH_MAX);
    int result = 0;
    if (e == NULL || src == NULL || dst == NULL) {
        u->no_memory++;
        note(j, from, "out of memory: the folder was not looked into");
    } else {
        while (!interrupted(j) && (result = vfs_readdir(dir, e)) == 1) {
            if (strcmp(e->name, ".") == 0 || strcmp(e->name, "..") == 0)
                continue;
            if ((size_t)ksnprintf(src, FILE_PATH_MAX, "%s/%s", from, e->name) >= FILE_PATH_MAX ||
                (size_t)ksnprintf(dst, FILE_PATH_MAX, "%s/%s", to, e->name) >= FILE_PATH_MAX) {
                u->too_long++;
                ksnprintf(src, FILE_PATH_MAX, "a path too long (over %u characters) with the "
                          "name \"%s\"", FILE_PATH_MAX - 1, e->name);
                note(j, from, src);
                continue;
            }
            if (e->type == FILE_TYPE_DIR) {
                tree(j, src, dst, depth + 1);
            } else if (e->type == FILE_TYPE_LINK) {
                if (!j->planning)
                    link_one(j, src, dst);
            } else if (e->type == FILE_TYPE_FILE) {
                struct file_info info;
                if (vfs_stat(src, &info) == 0) {
                    file(j, src, dst, info.size);
                } else if (!sides_gone(j)) {
                    u->unknown++;
                    note(j, src, "could not be looked at");
                }
            } else {
                u->unknown++;
                note(j, src, "not a file, folder or link");
            }
        }
        /* 0 is the end of the folder; anything else cut the listing short
         * (and Ctrl+C or a failure elsewhere stopped it: said at the end). */
        if (result < 0 && !sides_gone(j)) {
            u->cut_short++;
            note(j, from, result == -EIO ? "the folder could not be read to its end (a disk "
                                           "error): what is after that was not seen"
                                         : "the folder could not be read to its end");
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

/* DEST/recover-report.txt, whole and on the disk: 0, or why not. */
static int save_report(struct job *j, const char *dest_root)
{
    if (j->report_full && j->report_used < REPORT_MAX) {
        /* report_line kept REPORT_LAST bytes for this. */
        size_t n = ksnprintf(j->report + j->report_used, REPORT_MAX - j->report_used,
                             "... and more, not listed: the report is full\n");
        if (j->report_used + n < REPORT_MAX)
            j->report_used += n;
        report_used_seen(j);
    }
    char *path = kmalloc(FILE_PATH_MAX);
    if (path == NULL)
        return -ENOMEM;
    int err = (size_t)ksnprintf(path, FILE_PATH_MAX, "%s/recover-report.txt",
                                strcmp(dest_root, "/") == 0 ? "" : dest_root) >= FILE_PATH_MAX
              ? -ENAMETOOLONG : 0;
    struct vfs_file *f;
    if (err == 0)
        err = faults.report_error;
    if (err == 0)
        err = vfs_open(path, FILE_WRITE | FILE_CREATE | FILE_TRUNCATE, &f);
    if (err == 0) {
        long n = vfs_write(f, j->report, j->report_used);
        vfs_close(f);
        err = n == (long)j->report_used ? vfs_sync_path(path) : n < 0 ? (int)n : -ENOSPC;
    }
    kfree(path);
    return err;
}

/* What the walk missed, in a few words per kind. */
static void say_unseen(const struct unseen *u, const char *indent)
{
    struct { uint64_t n; const char *what; } kinds[] = {
        { u->unopened, "folder(s) could not be opened" },
        { u->cut_short, "folder(s) could not be read to their end" },
        { u->too_long, "name(s) make a path too long" },
        { u->too_deep, "folder(s) are nested too deep" },
        { u->no_memory, "folder(s) were not looked into: out of memory" },
        { u->unknown, "entr(ies) could not be looked at" },
    };
    for (size_t i = 0; i < sizeof kinds / sizeof kinds[0]; i++)
        if (kinds[i].n > 0)
            kprintf("%s%lu %s\n", indent, (unsigned long)kinds[i].n, kinds[i].what);
}

static void usage(void)
{
    kprintf("Usage: recover SOURCE DEST            copy a file or a folder (and all in it)\n"
            "                                      into the folder DEST on another disk,\n"
            "                                      checking each copy; run it again to\n"
            "                                      continue\n"
            "       recover --partial SOURCE DEST  the same, when not all of SOURCE can be\n"
            "                                      listed: copy what can be seen\n");
}

void cmd_recover(const char *args)
{
    char line[SHELL_LINE_MAX];
    const char *words[4];
    strlcpy(line, args != NULL ? args : "", sizeof line);
    int count = shell_split(line, words, 4);
    bool partial = count == 3 && strcmp(words[0], "--partial") == 0;
    if (count != 2 && !partial) {
        usage();
        return;
    }
    const char *typed_from = words[partial ? 1 : 0], *typed_into = words[partial ? 2 : 1];
    if (!shell_is_root()) {
        kprintf("recover: only root recovers files ('sudo recover ...')\n");
        return;
    }
    char *from = kmalloc(FILE_PATH_MAX), *into = kmalloc(FILE_PATH_MAX),
         *to = kmalloc(FILE_PATH_MAX);
    struct job *j = kzalloc(sizeof *j);
    int hold = -1;                      /* power_hold's */
    if (from == NULL || into == NULL || to == NULL || j == NULL) {
        kprintf("recover: out of memory\n");
        goto out;
    }
    j->partial = partial;
    struct file_info src_info, dst_info;
    int err;
    if ((err = shell_path(typed_from, from)) < 0) {
        kprintf("recover: %s: %s\n", typed_from, error_name(err));
        goto out;
    }
    if ((err = vfs_stat(from, &src_info)) < 0) {
        shell_fail("recover", "read", from, err);
        goto out;
    }
    if ((err = shell_path(typed_into, into)) < 0 || (err = vfs_stat(into, &dst_info)) < 0 ||
        dst_info.type != FILE_TYPE_DIR) {
        kprintf("recover: %s is not a folder (mount the disk to copy onto first)\n",
                typed_into);
        goto out;
    }
    struct fs_info src_fs, dst_fs;
    if (vfs_statfs(from, &src_fs) < 0 || vfs_statfs(into, &dst_fs) < 0 ||
        !identify(from, &j->source) || !identify(into, &j->dest)) {
        kprintf("recover: can't tell which disks these are on\n");
        goto out;
    }
    j->from_root = from;
    j->into = into;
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
    j->dest_fat32 = strncmp(dst_fs.type, "fat", 3) == 0;     /* FAT32, 16 or 12 */
    j->block = dst_fs.block_size;
    j->a = kmalloc(CHUNK);
    j->b = kmalloc(CHUNK);
    j->report = kmalloc(REPORT_MAX);
    if (j->a == NULL || j->b == NULL || j->report == NULL) {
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
    if (j->source_gone) {
        kprintf("recover: %s disappeared while it was being looked at (unplugged or "
                "unmounted?). Nothing was copied.\n", from);
        goto out;
    }
    uint64_t need_bytes = j->need_bytes + j->stage_bytes;
    char total[24], need[24], free_text[24];
    size_text(j->bytes, total, sizeof total);
    size_text(need_bytes, need, sizeof need);
    size_text(dst_fs.free_bytes, free_text, sizeof free_text);
    kprintf("%lu file%s in %lu folder%s, %s; to write: up to %s; free on %s: %s\n",
            (unsigned long)j->files, s_if(j->files), (unsigned long)j->folders,
            s_if(j->folders), total, need, dst_disk[0] ? dst_disk : into, free_text);
    if (j->stage_bytes > 0) {
        size_text(j->stage_bytes, need, sizeof need);
        kprintf("  (that counts %s for a copy already there being made again, if it turns "
                "out to differ:\n  the new copy is written next to it before the old one "
                "goes)\n", need);
    }
    uint64_t unseen = unseen_total(&j->plan_unseen);
    if (unseen > 0) {
        kprintf("Not all of %s could be listed:\n", from);
        say_unseen(&j->plan_unseen, "  ");
        if (!partial) {
            kprintf("recover: nothing was copied, as the count above is not the whole of "
                    "%s.\n  'recover --partial %s %s' copies what can be seen, and lists "
                    "the rest.\n", from, typed_from, typed_into);
            goto out;
        }
        kprintf("--partial: copying what can be seen; the rest is listed at the end.\n");
    }
    if (need_bytes > dst_fs.free_bytes) {
        size_text(need_bytes - dst_fs.free_bytes, need, sizeof need);
        kprintf("recover: not enough room on %s: %s more is needed. Nothing was copied;\n"
                "copy a smaller folder, or onto a bigger disk.\n", into, need);
        goto out;
    }
    j->shown = 0;

    /* 2. The copy. The shutdown waits for it to stop (shell/power.h). */
    hold = power_hold("recover");
    if (hold < 0) {
        kprintf("recover: %s\n", hold == -EBUSY ? "the computer is shutting down; nothing "
                "was copied" : "too much disk work at once; try again later");
        goto out;
    }
    struct cred me = cred_current();
    security_event(SECURITY_EVENT_RECOVERY, me.uid, 0, from, "recover %s -> %s: started%s",
                   from, into, partial ? " (--partial)" : "");
    kprintf("Copying into %s (Ctrl+C stops; the same command continues)\n", to);
    j->started = j->last_progress = timer_uptime_ms();
    if (src_info.type == FILE_TYPE_DIR)
        tree(j, from, to, 0);
    else
        file(j, from, to, src_info.size);
    if (!j->source_gone && j->fatal == 0 && !still_there(into, &j->dest))
        j->fatal = -ENODEV;
    if (j->fatal == 0 && vfs_sync_path(into) < 0)
        j->fatal = -EIO;
    progress(j, true);

    /* 3. What happened. */
    uint64_t skipped = j->failed + j->too_big + j->links;
    uint64_t missed = unseen_total(&j->unseen);
    bool whole = missed == 0 && !j->stopped && !j->fatal && !j->source_gone;
    const char *how;
    if (j->source_gone)
        how = "Source disappeared";
    else if (j->fatal)
        how = "Destination failure";
    else if (j->stopped)
        how = "Interrupted";
    else if (missed > 0)
        how = "Partial: not all of the source could be listed";
    else if (j->failed > 0)
        how = "Complete, with unreadable files";
    else if (skipped > 0)
        how = "Complete, with files skipped";
    else
        how = "Complete";
    char done[24], same[24];
    size_text(j->done_bytes, done, sizeof done);
    size_text(j->same_bytes, same, sizeof same);
    kprintf("%s: %lu file%s copied and checked (%s), %lu already there (%s), %lu skipped",
            how, (unsigned long)j->done_files, s_if(j->done_files), done,
            (unsigned long)j->same_files, same, (unsigned long)skipped);
    if (j->failed > 0)
        kprintf(" (%lu unreadable)", (unsigned long)j->failed);
    if (j->too_big > 0)
        kprintf(" (%lu too big for FAT32)", (unsigned long)j->too_big);
    if (j->links > 0)
        kprintf(" (%lu symbolic link%s)", (unsigned long)j->links, s_if(j->links));
    if (j->relinked > 0)
        kprintf(", %lu symbolic link%s replaced (%s pointed elsewhere)",
                (unsigned long)j->relinked, s_if(j->relinked), j->relinked == 1 ? "it" : "they");
    kprintf(".\n");
    if (whole)
        kprintf("All of %s was listed and looked at.\n", from);
    else if (missed > 0)
        say_unseen(&j->unseen, "  Not seen: ");
    if (j->source_gone)
        kprintf("%s is gone (unplugged or unmounted?). What was copied is kept; plug it in "
                "again, then 'recover %s%s %s' continues.\n", from, partial ? "--partial " : "",
                typed_from, typed_into);
    else if (j->fatal == -ENODEV)
        kprintf("The disk being written to is gone (unplugged or unmounted?). Mount it again "
                "(or another disk), then run the same command again.\n");
    else if (j->fatal)
        kprintf("The disk being written to failed: %s. Free some room or use another disk, "
                "then run the same command again.\n", error_name(j->fatal));
    else if (j->shutdown)
        kprintf("Stopped: the computer is shutting down. 'recover %s%s %s' continues after "
                "the next start.\n", partial ? "--partial " : "", typed_from, typed_into);
    else if (j->stopped)
        kprintf("Interrupted by Ctrl+C. 'recover %s%s %s' continues.\n",
                partial ? "--partial " : "", typed_from, typed_into);
    if (skipped + missed + j->relinked > 0) {
        int saved = j->fatal == -ENODEV ? -ENODEV : save_report(j, into);
        if (saved == 0)
            kprintf("The list of what was skipped%s: %s/recover-report.txt%s\n",
                    j->relinked > 0 ? " or replaced" : "", strcmp(into, "/") == 0 ? "" : into,
                    j->report_full ? " (the first part of it: the list was too long)" : "");
        else
            kprintf("Report could not be saved (%s): recover-report.txt was not written; "
                    "what was skipped is listed above (the first %u).\n", error_name(saved),
                    SHOWN_FAILURES);
    }
    security_event(SECURITY_EVENT_RECOVERY, me.uid, 0, from,
                   "recover %s -> %s: %s, %lu copied, %lu already there, %lu skipped, "
                   "%lu not listed, %lu links replaced", from, into, how,
                   (unsigned long)j->done_files, (unsigned long)j->same_files,
                   (unsigned long)skipped, (unsigned long)missed, (unsigned long)j->relinked);
out:
    power_release(hold);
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
 * forever, and what a link points to is counted where it is. A folder that
 * can't be opened or read to its end sets *missed. */
static uint64_t tree_bytes(const char *path, int depth, uint64_t mark, uint64_t *files,
                           bool *stopped, bool *missed)
{
    if (*stopped)
        return 0;
    struct vfs_file *dir;
    if (depth > DEPTH_MAX || vfs_open(path, FILE_READ | FILE_DIRECTORY, &dir) < 0) {
        *missed = true;
        return 0;
    }
    uint64_t total = 0;
    struct file_entry *e = kmalloc(sizeof *e);
    char *child = kmalloc(FILE_PATH_MAX);
    int result = 0;
    if (e == NULL || child == NULL)
        *missed = true;
    while (e != NULL && child != NULL && (result = vfs_readdir(dir, e)) == 1) {
        if (shell_break_pressed(mark)) {
            *stopped = true;
            break;
        }
        if (strcmp(e->name, ".") == 0 || strcmp(e->name, "..") == 0)
            continue;
        if ((size_t)ksnprintf(child, FILE_PATH_MAX, "%s/%s", strcmp(path, "/") == 0 ? "" : path,
                              e->name) >= FILE_PATH_MAX) {
            *missed = true;
            continue;
        }
        if (e->type == FILE_TYPE_DIR) {
            total += tree_bytes(child, depth + 1, mark, files, stopped, missed);
        } else if (e->type == FILE_TYPE_FILE) {
            struct file_info info;
            if (vfs_lstat(child, &info) == 0 && info.type == FILE_TYPE_FILE) {
                total += info.size;
                (*files)++;
            } else {
                *missed = true;
            }
        }
    }
    if (result < 0)
        *missed = true;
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
    if (path == NULL || child == NULL || e == NULL) {
        kprintf("du: out of memory\n");
        goto out;
    }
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
    bool stopped = false, missed = false;
    int result = 0;
    while (!stopped && (result = vfs_readdir(dir, e)) == 1) {
        if (strcmp(e->name, ".") == 0 || strcmp(e->name, "..") == 0)
            continue;
        entries++;
        if ((size_t)ksnprintf(child, FILE_PATH_MAX, "%s/%s", strcmp(path, "/") == 0 ? "" : path,
                              e->name) >= FILE_PATH_MAX) {
            missed = true;
            continue;
        }
        if (e->type == FILE_TYPE_DIR) {
            uint64_t n = 0;
            bool here = false;
            uint64_t bytes = tree_bytes(child, 1, mark, &n, &stopped, &here);
            char text[24];
            size_text(bytes, text, sizeof text);
            kprintf("%10s  %6lu files  %s/%s\n", text, (unsigned long)n, e->name,
                    here ? "  (not all of it could be read)" : "");
            total += bytes;
            files += n;
            missed |= here;
        } else if (e->type == FILE_TYPE_FILE) {
            struct file_info info;
            if (vfs_lstat(child, &info) == 0 && info.type == FILE_TYPE_FILE) {
                loose += info.size;
                files++;
            } else {
                missed = true;
            }
        }
    }
    if (!stopped && result < 0)
        missed = true;
    total += loose;
    char text[24];
    if (entries == 0) {
        if (missed)
            kprintf("The folder %s could not be read.\n", path);
        else
            kprintf("The folder %s is empty.\n", path);
        goto out;
    }
    if (loose > 0) {
        size_text(loose, text, sizeof text);
        kprintf("%10s  (the files directly in %s)\n", text, path);
    }
    size_text(total, text, sizeof text);
    kprintf("%10s  %6lu files  in all%s\n", text, (unsigned long)files,
            stopped  ? " (stopped by Ctrl+C: not all counted)" :
            missed   ? " (not all could be read: at least this much)" : "");
out:
    if (dir != NULL)
        vfs_close(dir);
    kfree(path);
    kfree(child);
    kfree(e);
}
