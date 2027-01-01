/*
 * recover_cmds.c - getting files off a computer that doesn't start:
 * `recover SOURCE DEST` (root) copies a file or a whole folder tree onto
 * another disk, carefully; `du [PATH]` says how big folders are.
 *
 * recover, step by step:
 *
 *   1. Plan: walk SOURCE, count its files and bytes - and what DEST
 *      already holds from an earlier run. Refuse before copying anything
 *      when DEST is on the same physical disk as SOURCE (a disk being
 *      rescued is never written - an encrypted volume counts as the disk
 *      under it: block_physical_disk), when DEST is SOURCE itself, or
 *      hasn't the room (rounded up to its clusters). DEST inside SOURCE
 *      (`recover / /disk1`) is allowed: the walk passes DEST by. A walk
 *      that could not see everything - a folder that can't be opened or
 *      read to its end, a path too long, folders nested too deep, too
 *      little memory - stops here too, saying what was missed: `recover
 *      --partial SOURCE DEST` copies what can be seen anyway.
 *   2. Copy each file into DEST/.recover-staging/fN (a folder of recover's
 *      own, so its temporary names can never be a name of SOURCE: a real
 *      "report.doc.old" or "video.mkv.part" is a file like any other),
 *      hashing what is read (SHA-256); write it to the disk, read it back
 *      from the file system past the page cache and hash that; only when
 *      both hashes agree is it moved to its name - over an older copy by
 *      the file system's atomic replace (docs/SAFE_SAVING.md: after a
 *      power cut the name holds the older copy or the new one, never
 *      neither). A file that can't be read - a bad sector, a Windows file
 *      in a form Kovalen can't read - is tried once more, then skipped,
 *      and the copy goes on.
 *   3. Again: a file already in DEST with the same size is compared byte
 *      for byte; when equal it is skipped. So running the same command
 *      after Ctrl+C, a full stick or a pulled cable continues where it
 *      stopped; a copy that was not finished never got its name. The
 *      staging folder is emptied at the start of a run - except on FAT
 *      and exFAT, where a rename cut by a power cut can leave one file
 *      under two names (the volume's check takes one back): there,
 *      leftovers stop the run until the disk was checked (`fsck DEV
 *      repair`) and the folder deleted, as deleting one of two such names
 *      would free the other's data. The plan counts room for one file
 *      being copied again (the biggest), since a different one is
 *      replaced only after the new copy is checked.
 *   4. Report: what was copied, already there, skipped and why, renamed,
 *      and whether all of SOURCE could be listed; the list is also written
 *      to DEST/recover-report.txt (and said so only once it is on the
 *      disk). The start and the end go into the security log.
 *
 * DEST IS NEVER FOLLOWED THROUGH A LINK (audit 13): every change in DEST
 * is a confined lookup (vfs.h "CONFINED LOOKUPS") below DEST, opened
 * FILE_NO_LINKS - a link met on the way or at the end is refused
 * (-ELOOP), and so is another volume mounted inside DEST (-EXDEV). A
 * hostile source can't make root write anywhere else: a link "x" it left
 * in DEST in an earlier run, and a folder "x" in SOURCE now, skip that
 * folder ("a link has its name in the destination") instead of writing
 * through it.
 *
 * NAMES DEST CAN'T HOLD. FAT and exFAT refuse "*:<>?\| and control
 * characters, a dot or a space at the end, and text that isn't UTF-8;
 * and they don't tell upper and lower case apart. Onto them, by this
 * rule (the same on every run, so a second run finds the first's copies):
 *   - each character they can't hold becomes '_' ("2024: taxes" ->
 *     "2024_ taxes", "backup." -> "backup_");
 *   - a name that is then the same (case ignored) as one used before in
 *     that folder in this walk - "notes.txt" after "Notes.txt" - gets
 *     " (2)", " (3)", ... before its extension ("notes (2).txt").
 * Each name changed is listed with its new name, on the screen and in
 * the report, and the summary counts them: never a silent merge. A name
 * DEST refuses anyway (any other file system's rules) skips that file or
 * folder, listed, and the walk goes on. The names recover keeps for
 * itself directly in DEST (.recover-staging, recover-report.txt) are
 * given " (2)" the same way when SOURCE's own name is one of them.
 *
 * Names from SOURCE are shown escaped (control characters, DEL, C1
 * controls and bytes that aren't UTF-8 as \xNN, '\' as "\\"): a hostile
 * disk's names can't move the cursor, clear the screen or retitle a
 * window, on the screen or in the report.
 *
 * Before each file both sides are looked at again: a SOURCE or DEST that
 * was unmounted or pulled out stops the copy ("Source disappeared",
 * "Destination failure") - never a silent copy into the empty folder a
 * volume was mounted on. One recover runs at a time (its staging folder
 * is its own).
 *
 * Files of 4 GiB or more can't be on FAT32: they are listed, not copied.
 * Dates and owners are not kept (FAT32 keeps no owners).
 *
 * Symbolic links are never followed inside SOURCE (a link to a folder
 * above would copy forever): each is made again in DEST, or - where DEST
 * can't hold links (FAT32, exFAT) - listed in the report, not copied. A
 * link already in DEST that points elsewhere is replaced (and listed;
 * if making the new one fails, the older one is made again); anything
 * else with its name is left alone.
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
#define STAGING        ".recover-staging"   /* in DEST: recover's own folder  */
#define REPORT_NAME    "recover-report.txt"
#define ALIKE_MAX      1000                 /* "NAME (2)" up to "NAME (999)" */
#define SHOWN_MAX      (4 * FILE_PATH_MAX * 2 + 64)  /* an escaped line part  */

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

/* The names used so far in one folder of DEST, by a 64-bit hash of the
 * name as DEST compares names (case ignored on FAT and exFAT). Open
 * addressing; 0 marks a free slot (a key is never 0). */
struct names {
    uint64_t *slot;
    size_t    capacity, used;
    bool      fold;                 /* upper and lower case are one       */
};

struct job {
    bool     planning;
    bool     partial;               /* --partial: copy what can be seen  */
    /* The plan. */
    uint64_t files, bytes, folders, plan_links;
    uint64_t need_bytes;            /* what still has to be written      */
    uint64_t stage_bytes;           /* + the biggest same-sized file that
                                     * may have to be copied again       */
    struct unseen plan_unseen;
    /* The copy. */
    uint64_t done_files, done_bytes, same_files, same_bytes;
    uint64_t failed, too_big, links;
    uint64_t skipped_folders;       /* folders DEST refused (and all in them) */
    uint64_t renamed;               /* names changed for DEST            */
    uint64_t relinked;              /* links in DEST that pointed elsewhere */
    uint64_t staged;                /* the next staging file's number    */
    struct unseen unseen;
    bool     stopped;
    bool     shutdown;              /* stopped: the computer shuts down  */
    bool     source_gone;
    int      fatal;                 /* DEST went wrong: stop everything  */
    /* SOURCE and DEST. */
    const char *from_root, *into;
    const char *skip;               /* DEST inside SOURCE: its path there */
    const char *own_at;             /* DEST is SOURCE: the folder whose
                                     * STAGING is recover's own, passed by */
    struct volume_id source, dest;
    bool     dest_fat32;
    bool     fat_like;              /* FAT or exFAT: their names, their renames */
    bool     dest_links;            /* DEST may hold links (not FAT-like) */
    uint32_t block;
    struct vfs_file *held;          /* the DEST base while planning       */
    /* Everything else. */
    uint64_t mark, started, last_progress;
    uint8_t *a, *b;
    char    *report;
    size_t   report_used;
    bool     report_full;           /* lines were left out of the report */
    size_t   shown;
};

/* Tests only (recover_test_faults). One recover runs at a time (`running`),
 * so these are never raced. */
static struct recover_faults faults;
static unsigned allocations;
static size_t report_used_most;         /* the most a report ever held      */
static bool running;                    /* a recover is under way           */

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

/* For the test runner (src/test/ktest_knobs.c): switched off after every
 * test; true if it was still on. */
bool recover_test_faults_disarm(void)
{
    bool was = faults.fail_allocation != 0 || faults.replace_error != 0 ||
               faults.report_error != 0 || faults.relink_error != 0 ||
               faults.before_file != NULL;
    recover_test_faults(NULL);
    return was;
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

/* ---------------------------------------------------------- names -- */

/* How long the UTF-8 sequence starting at `p` is (1-4), or 0 when it is
 * not UTF-8 (a stray continuation byte, an overlong form, a surrogate,
 * past U+10FFFF, or cut short). */
static size_t utf8_length(const unsigned char *p)
{
    unsigned char c = p[0];
    if (c < 0x80)
        return 1;
    size_t n = c >= 0xC2 && c <= 0xDF ? 2 : c >= 0xE0 && c <= 0xEF ? 3 :
               c >= 0xF0 && c <= 0xF4 ? 4 : 0;
    if (n == 0)
        return 0;
    unsigned char low = 0x80, high = 0xBF;          /* the second byte's range */
    if (c == 0xE0)
        low = 0xA0;
    else if (c == 0xED)
        high = 0x9F;
    else if (c == 0xF0)
        low = 0x90;
    else if (c == 0xF4)
        high = 0x8F;
    if (p[1] < low || p[1] > high)
        return 0;
    for (size_t i = 2; i < n; i++)
        if (p[i] < 0x80 || p[i] > 0xBF)
            return 0;
    return n;
}

/*
 * `in` as it may be shown: a byte below 0x20, DEL, a C1 control (U+0080 -
 * U+009F) and a byte that isn't UTF-8 become \xNN (each byte), '\' is
 * "\\". What doesn't fit in `size` is cut, at a whole character, with
 * "...". A hostile disk's names never reach the terminal as controls.
 */
static void shown(const char *in, char *out, size_t size)
{
    size_t o = 0;
    const unsigned char *p = (const unsigned char *)in;
    while (*p != '\0') {
        size_t n = utf8_length(p);
        char piece[16];
        size_t len;
        if (n == 0 || p[0] < 0x20 || p[0] == 0x7F || (n == 2 && p[0] == 0xC2 && p[1] < 0xA0)) {
            size_t bytes = n == 0 ? 1 : n;
            len = 0;
            for (size_t i = 0; i < bytes; i++)
                len += ksnprintf(piece + len, sizeof piece - len, "\\x%02x", p[i]);
            n = bytes;
        } else if (p[0] == '\\') {
            memcpy(piece, "\\\\", 2);
            len = 2;
        } else {
            memcpy(piece, p, n);
            len = n;
        }
        if (o + len + 4 > size) {                   /* room for "..." and '\0' */
            if (o + 4 <= size) {
                memcpy(out + o, "...", 3);
                o += 3;
            }
            break;
        }
        memcpy(out + o, piece, len);
        o += len;
        p += n;
    }
    out[o] = '\0';
}

/* Is `c` a character FAT and exFAT can't hold in a name? */
static bool fat_refuses(unsigned char c)
{
    return c < 0x20 || (c != '\0' && strchr("\"*/:<>?\\|", c) != NULL);
}

/* `name` as FAT and exFAT can hold it (the rule at the top): true when it
 * changed. `out` holds FILE_NAME_MAX bytes; the length never grows. */
static bool fat_escape(const char *name, char *out)
{
    bool changed = false;
    size_t o = 0;
    const unsigned char *p = (const unsigned char *)name;
    while (*p != '\0' && o + 1 < FILE_NAME_MAX) {
        size_t n = utf8_length(p);
        if (n == 0 || fat_refuses(p[0])) {
            out[o++] = '_';
            p++;
            changed = true;
            continue;
        }
        if (o + n >= FILE_NAME_MAX)
            break;
        memcpy(out + o, p, n);
        o += n;
        p += n;
    }
    out[o] = '\0';
    if (o > 0 && (out[o - 1] == '.' || out[o - 1] == ' ')) {
        out[o - 1] = '_';
        changed = true;
    }
    return changed;
}

/* `base` with " (k)" before its extension ("notes.txt" -> "notes (2).txt";
 * no extension, or a name starting with its only dot: at the end). The
 * stem is shortened, at a whole character, to stay a name DEST can hold.
 * `out` holds FILE_NAME_MAX bytes. */
static void numbered(const char *base, unsigned k, char *out)
{
    char suffix[16];
    size_t s = ksnprintf(suffix, sizeof suffix, " (%u)", k);
    size_t length = strlen(base);
    const char *dot = strrchr(base, '.');
    size_t stem = dot != NULL && dot != base && dot[1] != '\0' ? (size_t)(dot - base) : length;
    size_t ext = length - stem;
    while (stem > 0 && stem + s + ext >= FILE_NAME_MAX) {
        stem--;
        while (stem > 0 && ((unsigned char)base[stem] & 0xC0) == 0x80)
            stem--;                                 /* not inside a character */
    }
    if (stem + s + ext >= FILE_NAME_MAX) {          /* the extension alone is too long */
        ext = FILE_NAME_MAX - 1 - stem - s;
        while (ext > 0 && ((unsigned char)base[stem + ext] & 0xC0) == 0x80)
            ext--;                                  /* not inside a character */
    }
    memcpy(out, base, stem);
    memcpy(out + stem, suffix, s);
    memcpy(out + stem + s, base + stem, ext);
    out[stem + s + ext] = '\0';
}

static uint64_t name_key(const char *name, bool fold)
{
    uint64_t h = 0xcbf29ce484222325ull;                 /* FNV-1a */
    for (const unsigned char *p = (const unsigned char *)name; *p != '\0'; p++) {
        unsigned char c = *p;
        if (fold && c >= 'a' && c <= 'z')
            c = (unsigned char)(c - 32);
        h = (h ^ c) * 0x100000001b3ull;
    }
    return h | 1;                                       /* never 0: a free slot */
}

static void names_free(struct names *n)
{
    kfree(n->slot);
    n->slot = NULL;
    n->capacity = n->used = 0;
}

/* Take the name with `key`: 0, -EEXIST (taken already), -ENOMEM. */
static int names_take(struct names *n, uint64_t key)
{
    if ((n->used + 1) * 2 > n->capacity) {
        size_t capacity = n->capacity ? n->capacity * 2 : 64;
        uint64_t *slot = walk_alloc(capacity * sizeof *slot);
        if (slot == NULL)
            return -ENOMEM;
        memset(slot, 0, capacity * sizeof *slot);
        for (size_t i = 0; i < n->capacity; i++) {
            if (n->slot[i] == 0)
                continue;
            size_t at = (size_t)(n->slot[i] & (capacity - 1));
            while (slot[at] != 0)
                at = (at + 1) & (capacity - 1);
            slot[at] = n->slot[i];
        }
        kfree(n->slot);
        n->slot = slot;
        n->capacity = capacity;
    }
    size_t at = (size_t)(key & (n->capacity - 1));
    while (n->slot[at] != 0) {
        if (n->slot[at] == key)
            return -EEXIST;
        at = (at + 1) & (n->capacity - 1);
    }
    n->slot[at] = key;
    n->used++;
    return 0;
}

/*
 * The name a SOURCE entry gets in DEST (the rule at the top): `out`
 * (FILE_NAME_MAX bytes), and in *why the reason when it differs from
 * `name` (NULL when it doesn't). `set`: the folder's names so far (NULL
 * where no two names can be one in DEST: a folder of a case-sensitive
 * DEST below its top). 0, -ENOMEM, -EEXIST (ALIKE_MAX names alike).
 */
static int dest_name(struct job *j, struct names *set, const char *name, char *out,
                     const char **why)
{
    char *base = kmalloc(FILE_NAME_MAX);
    if (base == NULL)
        return -ENOMEM;
    *why = NULL;
    if (j->fat_like && fat_escape(name, base))
        *why = "this disk can't hold some of its characters (\"*/:<>?\\| , control characters, "
               "text that isn't UTF-8, or a dot or space at the end)";
    else
        strlcpy(base, name, FILE_NAME_MAX);
    int err = -EEXIST;
    for (unsigned k = 1; set != NULL && k < ALIKE_MAX && err == -EEXIST; k++) {
        if (k == 1)
            strlcpy(out, base, FILE_NAME_MAX);
        else
            numbered(base, k, out);
        err = names_take(set, name_key(out, set->fold));
        if (err == 0 && k > 1)
            *why = "another name in its folder is the same on this disk (it doesn't tell upper "
                   "and lower case apart, or characters were changed), or is one recover "
                   "keeps for itself";
    }
    if (set == NULL) {
        strlcpy(out, base, FILE_NAME_MAX);
        err = 0;
    }
    kfree(base);
    return err;
}

/* --------------------------------------------------------- the report -- */

/* What a line may never take: room for the report's last line (and its
 * '\0'), "the report is full". */
#define REPORT_LAST 80

static void report_used_seen(const struct job *j)
{
    if (j->report_used > report_used_most)
        report_used_most = j->report_used;
}

/* A line for the report; `a` and `b` are shown as they are (the callers
 * escape names first). */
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

/* A line on the screen (the first few) and in the report: `format` with
 * `a` and `b` escaped (shown). */
static void tell(struct job *j, const char *format, const char *a, const char *b,
                 bool to_report)
{
    char *text = kmalloc(2 * SHOWN_MAX);
    if (text == NULL) {
        if (j->shown < SHOWN_FAILURES)
            kprintf("  (a line about %s could not be shown: out of memory)\n",
                    j->planning ? "the plan" : "the copy");
        j->shown++;
        return;
    }
    shown(a, text, SHOWN_MAX);
    shown(b, text + SHOWN_MAX, SHOWN_MAX);
    if (j->shown < SHOWN_FAILURES) {
        kprintf("  ");
        kprintf(format, text, text + SHOWN_MAX);
    } else if (j->shown == SHOWN_FAILURES) {
        kprintf("  ... (more; %s)\n", j->planning ? "the counts below are complete"
                                                  : "the rest are in " REPORT_NAME);
    }
    j->shown++;
    if (to_report)
        report_line(j, format, text, text + SHOWN_MAX);
    kfree(text);
}

/* A line for the report (and the first few on the screen). While
 * planning: what the walk could not see. */
static void note(struct job *j, const char *path, const char *why)
{
    tell(j, j->planning ? "can't list %s: %s\n" : "skipped %s: %s\n", path, why, !j->planning);
}

/* SOURCE's `from` is `name` in DEST, for `why`: counted, said, reported. */
static void say_renamed(struct job *j, const char *from, const char *name, const char *why)
{
    j->renamed++;
    size_t size = FILE_NAME_MAX + 320;
    char *text = kmalloc(size);
    if (text != NULL)
        ksnprintf(text, size, "now \"%s\" - %s", name, why);
    tell(j, "renamed %s: %s\n", from, text != NULL ? text : name, true);
    kfree(text);
}

/* ------------------------------------------------------ the volumes -- */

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
    /* A shutdown from elsewhere: stop at the next step of the walk or
     * the copy, so the disks can be switched off cleanly (audit 13). */
    if (!j->stopped && power_shutting_down())
        j->stopped = j->shutdown = true;
    return j->stopped || j->fatal != 0 || j->source_gone;
}

/* Was the disk of a volume pulled out? (It stays mounted, its reads
 * failing, until no file is open there.) A device of that name with
 * another plug number is another stick put in its place. The physical
 * disk is looked at: an encrypted volume's is the one under it. */
static bool disk_gone(const struct volume_id *v)
{
    if (v->device[0] == '\0')
        return false;
    struct block_device *dev = block_get(v->device);
    bool gone = dev == NULL || dev->unregistered || dev->plug != v->plug ||
                block_physical_disk(dev)->detached;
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

/* DEST, opened as the base of every change in it: no link is followed
 * below it, no other volume entered (the top). While planning one base
 * is held; while copying each step opens its own, so that DEST can be
 * unmounted between two files (and that is seen: sides_gone). */
static int base_open(struct job *j, struct vfs_file **out)
{
    if (j->held != NULL) {
        *out = j->held;
        return 0;
    }
    return vfs_open(j->into, FILE_READ | FILE_DIRECTORY | FILE_NO_LINKS, out);
}

static void base_close(struct job *j, struct vfs_file *base)
{
    if (base != NULL && base != j->held)
        vfs_close(base);
}

/* `rel` (below DEST) as a whole path, for the person: into/rel. */
static void dest_path(const struct job *j, const char *rel, char *out)
{
    ksnprintf(out, FILE_PATH_MAX, "%s/%s", strcmp(j->into, "/") == 0 ? "" : j->into, rel);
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

/* ------------------------------------------------------- the copy -- */

/* SOURCE as the person typed it may be a link (followed, as they asked);
 * below it, nothing is followed (a link listed as a file or folder and
 * swapped in since is refused, never read through). */
static unsigned source_nofollow(const struct job *j, const char *from)
{
    return strcmp(from, j->from_root) == 0 ? 0 : FILE_NOFOLLOW;
}

/* Is the copy `rel` in DEST byte for byte the file `from`? */
static bool same_contents(struct job *j, struct vfs_file *base, const char *from,
                          const char *rel, uint64_t size)
{
    struct vfs_file *x, *y;
    if (vfs_open(from, FILE_READ | source_nofollow(j, from), &x) < 0)
        return false;
    if (vfs_open_beneath(base, rel, FILE_READ | FILE_NOFOLLOW, &y) < 0) {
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
    return err == -EROFS || err == -ENOSPC || err == -EIO || err == -ENODEV || err == -ESTALE;
}

/* The checked copy `staged` to its name `rel`: a plain rename where there
 * is nothing, the file system's atomic replace over an older copy (the
 * name holds the older or the new one, whatever happens). Anything else
 * with that name - a folder, a link - is never touched (-EEXIST). */
static int put_in_place(struct vfs_file *base, const char *staged, const char *rel)
{
    if (faults.replace_error != 0)
        return faults.replace_error;
    struct file_info old;
    int err = vfs_stat_beneath(base, rel, false, &old);
    if (err == -ENOENT)
        return vfs_rename_beneath(base, staged, rel, false, NULL);
    if (err < 0)
        return err;
    if (old.type != FILE_TYPE_FILE)
        return -EEXIST;
    return vfs_rename_beneath(base, staged, rel, true, NULL);
}

/* SOURCE's `from` into STAGING/fN, hashed both ways (-EPROTO: they
 * differ), then to `rel`. 0, or why not (the caller notes it); a DEST
 * error that would fail every file sets j->fatal. */
static int copy_one(struct job *j, struct vfs_file *base, const char *from, const char *rel,
                    uint64_t size)
{
    char staged[48];
    ksnprintf(staged, sizeof staged, STAGING "/f%lu", (unsigned long)j->staged++);
    struct vfs_file *in, *out;
    int err = vfs_open(from, FILE_READ | source_nofollow(j, from), &in);
    if (err < 0)
        return err;
    /* Made new, never an existing name (and so never followed). */
    err = vfs_open_beneath(base, staged, FILE_WRITE | FILE_CREATE | FILE_EXCLUSIVE, &out);
    if (err < 0) {
        vfs_close(in);
        if (dest_error(err) || err == -EEXIST || err == -ELOOP || err == -ENOENT)
            j->fatal = err;                 /* the staging folder itself is wrong */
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
    if (err == 0 && (err = vfs_sync_path(j->into)) < 0)
        j->fatal = err;
    if (err == 0 && (err = vfs_open_beneath(base, staged, FILE_READ | FILE_NOFOLLOW, &out)) == 0) {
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
    if (err == 0 && (err = put_in_place(base, staged, rel)) < 0 && dest_error(err))
        j->fatal = err;
    if (err < 0)
        vfs_unlink_beneath(base, staged);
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
    case -EEXIST:  return "something that isn't a file has its name in the destination "
                          "(left as it is)";
    case -ELOOP:   return "a symbolic link is on its way in the destination (never followed)";
    case -EXDEV:   return "another disk is mounted on its way in the destination";
    case -EBUSY:   return "the copy in the destination is open in a program";
    case -EINVAL:  return "the destination refuses its name";
    case -ENAMETOOLONG: return "its path in the destination is too long";
    default:       return error_name(err);
    }
}

/* SOURCE's file `from` -> `rel` below DEST. */
static void file(struct job *j, const char *from, const char *rel, uint64_t size)
{
    struct vfs_file *base;
    if (j->planning) {
        j->files++;
        j->bytes += size;
        if (j->dest_fat32 && size > FAT32_FILE_MAX)
            return;
        struct file_info there;
        bool same_size = base_open(j, &base) == 0 &&
                         vfs_stat_beneath(base, rel, false, &there) == 0 &&
                         there.type == FILE_TYPE_FILE && there.size == size;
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
    int err = base_open(j, &base);
    if (err < 0) {
        j->fatal = err;
        return;
    }
    struct file_info there;
    if (vfs_stat_beneath(base, rel, false, &there) == 0 && there.type == FILE_TYPE_FILE &&
        there.size == size && same_contents(j, base, from, rel, size)) {
        j->same_files++;
        j->same_bytes += size;
        progress(j, false);
        base_close(j, base);
        return;
    }
    if (interrupted(j)) {
        base_close(j, base);
        return;
    }
    uint64_t before = j->done_bytes;
    err = copy_one(j, base, from, rel, size);
    base_close(j, base);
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

/* A symbolic link: the same link in DEST, never what it points to. One
 * there already pointing elsewhere is replaced (and listed): removed, the
 * new one made, and the older one made again if that fails. */
static void link_one(struct job *j, const char *from, const char *rel)
{
    char *target = kmalloc(FILE_PATH_MAX), *old = kmalloc(FILE_PATH_MAX),
         *why = kmalloc(FILE_PATH_MAX * 2 + 64), *where = kmalloc(FILE_PATH_MAX);
    struct vfs_file *base = NULL;
    if (target == NULL || old == NULL || why == NULL || where == NULL) {
        j->links++;
        note(j, from, "a symbolic link: out of memory");
        goto out;
    }
    if (sides_gone(j))
        goto out;
    int err = base_open(j, &base);
    if (err < 0) {
        j->fatal = err;
        goto out;
    }
    bool replaced = false;
    err = vfs_readlink(from, target);
    if (err >= 0) {
        err = 0;
        struct file_info there;
        int looked = vfs_stat_beneath(base, rel, false, &there);
        if (looked == -ENOENT) {
            err = vfs_symlink_beneath(base, rel, target);
        } else if (looked < 0) {
            err = looked;
        } else if (there.type != FILE_TYPE_LINK) {
            err = -EEXIST;
        } else if (vfs_readlink_beneath(base, rel, old) >= 0 && strcmp(old, target) == 0) {
            goto out;                       /* the same link: already there */
        } else {
            if (vfs_readlink_beneath(base, rel, old) < 0)
                old[0] = '\0';
            err = vfs_unlink_beneath(base, rel);
            if (err == 0) {
                err = faults.relink_error != 0 ? faults.relink_error
                                               : vfs_symlink_beneath(base, rel, target);
                if (err < 0 && old[0] != '\0')
                    vfs_symlink_beneath(base, rel, old);    /* the older one back */
            }
            if (err == 0)
                replaced = true;
            if (old[0] == '\0')
                strlcpy(old, "(a target that can't be read)", FILE_PATH_MAX);
        }
    }
    if (replaced) {
        j->relinked++;
        ksnprintf(why, FILE_PATH_MAX * 2 + 64, "pointed to %s, now to %s (as in the source)",
                  old, target);
        dest_path(j, rel, where);
        tell(j, "replaced the link %s: %s\n", where, why, true);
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
                      err == -ELOOP || err == -EXDEV ? why_text(err) : error_name(err));
        note(j, from, why);
    }
out:
    base_close(j, base);
    kfree(target);
    kfree(old);
    kfree(why);
    kfree(where);
}

static struct unseen *unseen_of(struct job *j)
{
    return j->planning ? &j->plan_unseen : &j->unseen;
}

/* The folder `rel` below DEST, made (or there already, a folder): 0, or
 * why not - a per-name refusal (the caller skips the folder), or a DEST
 * failure (j->fatal set). */
static int make_folder(struct job *j, const char *rel)
{
    struct vfs_file *base;
    int err = base_open(j, &base);
    if (err < 0) {
        j->fatal = err;
        return err;
    }
    err = vfs_mkdir_beneath(base, rel, 0);
    if (err == -EEXIST) {
        struct file_info there;
        err = vfs_stat_beneath(base, rel, false, &there);
        if (err == 0 && there.type == FILE_TYPE_LINK)
            err = -ELOOP;
        else if (err == 0 && there.type != FILE_TYPE_DIR)
            err = -ENOTDIR;
    }
    base_close(j, base);
    if (dest_error(err) || err == -ENOMEM)
        j->fatal = err;
    return err;
}

static const char *folder_why(int err)
{
    switch (err) {
    case -ELOOP:   return "a symbolic link has its name in the destination (never followed): "
                          "the folder and all in it were not copied";
    case -ENOTDIR: return "something that isn't a folder has its name in the destination "
                          "(left as it is): the folder and all in it were not copied";
    case -EXDEV:   return "another disk is mounted there in the destination: the folder and "
                          "all in it were not copied";
    case -EINVAL:  return "the destination refuses its name: the folder and all in it were not "
                          "copied";
    case -ENAMETOOLONG: return "its path in the destination is too long: the folder and all in "
                               "it were not copied";
    default:       return error_name(err);
    }
}

/* Folder `from` of SOURCE -> `rel` below DEST. */
static void tree(struct job *j, const char *from, const char *rel, int depth)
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
        int err = make_folder(j, rel);
        if (err < 0) {
            if (j->fatal == 0) {
                j->skipped_folders++;
                note(j, from, folder_why(err));
            } else {
                char *where = kmalloc(FILE_PATH_MAX);
                if (where != NULL)
                    dest_path(j, rel, where);
                shell_fail("recover", "make", where != NULL ? where : rel, err);
                kfree(where);
            }
            return;
        }
    } else {
        j->folders++;
        struct vfs_file *base;
        struct file_info there;
        if (base_open(j, &base) == 0 && vfs_stat_beneath(base, rel, false, &there) < 0)
            j->need_bytes += rounded(1, j->block);     /* a new folder takes a cluster */
    }
    struct vfs_file *dir;
    int err = vfs_open(from, FILE_READ | FILE_DIRECTORY | source_nofollow(j, from), &dir);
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
    char *name = walk_alloc(FILE_NAME_MAX);
    /* Two names of this folder that are one in DEST: only where DEST
     * doesn't tell case apart or changes names (fat_like). */
    struct names set = { .fold = true };
    int result = 0;
    if (e == NULL || src == NULL || dst == NULL || name == NULL) {
        u->no_memory++;
        note(j, from, "out of memory: the folder was not looked into");
    } else {
        size_t into_length = strcmp(j->into, "/") == 0 ? 0 : strlen(j->into);
        while (!interrupted(j) && (result = vfs_readdir(dir, e)) == 1) {
            if (strcmp(e->name, ".") == 0 || strcmp(e->name, "..") == 0)
                continue;
            if ((size_t)ksnprintf(src, FILE_PATH_MAX, "%s/%s", strcmp(from, "/") == 0 ? "" : from,
                                  e->name) >= FILE_PATH_MAX) {
                u->too_long++;
                ksnprintf(src, FILE_PATH_MAX, "a path too long (over %u characters) with the "
                          "name \"%s\"", FILE_PATH_MAX - 1, e->name);
                note(j, from, src);
                continue;
            }
            /* DEST inside SOURCE: never copied into itself (nor its own
             * staging folder, where DEST is SOURCE). */
            if ((j->skip != NULL && strcmp(src, j->skip) == 0) ||
                (j->own_at != NULL && strcmp(from, j->own_at) == 0 &&
                 strcmp(e->name, STAGING) == 0)) {
                bool itself = j->skip != NULL && strcmp(src, j->skip) == 0;
                if (!j->planning)
                    tell(j, "passed by %s: %s\n", src,
                         itself ? "the destination itself" : "recover's own folder", true);
                continue;
            }
            const char *why;
            int named = dest_name(j, j->fat_like ? &set : NULL, e->name, name, &why);
            if (named < 0) {
                if (named == -ENOMEM) {
                    u->no_memory++;
                    note(j, src, "out of memory: not looked at");
                } else if (!j->planning) {
                    j->failed++;
                    note(j, src, "too many names in its folder are the same on this disk: not "
                                 "copied");
                }
                continue;
            }
            if ((size_t)ksnprintf(dst, FILE_PATH_MAX, "%s/%s", rel, name) >= FILE_PATH_MAX ||
                into_length + 1 + strlen(dst) >= FILE_PATH_MAX) {
                u->too_long++;
                ksnprintf(dst, FILE_PATH_MAX, "a path too long (over %u characters) with the "
                          "name \"%s\"", FILE_PATH_MAX - 1, e->name);
                note(j, from, dst);
                continue;
            }
            if (why != NULL && !j->planning)
                say_renamed(j, src, name, why);
            if (e->type == FILE_TYPE_DIR) {
                tree(j, src, dst, depth + 1);
            } else if (e->type == FILE_TYPE_LINK) {
                if (j->planning)
                    j->plan_links++;
                else
                    link_one(j, src, dst);
            } else if (e->type == FILE_TYPE_FILE) {
                struct file_info info;
                if (vfs_lstat(src, &info) == 0 && info.type == FILE_TYPE_FILE) {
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
    names_free(&set);
    kfree(e);
    kfree(src);
    kfree(dst);
    kfree(name);
    vfs_close(dir);
}

static const char *last_name(const char *path)
{
    const char *name = path;
    for (const char *p = path; *p; p++)
        if (*p == '/' && p[1] != '\0')
            name = p + 1;
    return name;
}

/* DEST/recover-report.txt, whole and on the disk: 0, or why not. Made
 * new below DEST (never through a link), then put in place as a file is. */
static int save_report(struct job *j)
{
    if (j->report_full && j->report_used < REPORT_MAX) {
        /* report_line kept REPORT_LAST bytes for this. */
        size_t n = ksnprintf(j->report + j->report_used, REPORT_MAX - j->report_used,
                             "... and more, not listed: the report is full\n");
        if (j->report_used + n < REPORT_MAX)
            j->report_used += n;
        report_used_seen(j);
    }
    int err = faults.report_error;
    struct vfs_file *base = NULL, *f;
    char staged[48];
    ksnprintf(staged, sizeof staged, STAGING "/f%lu", (unsigned long)j->staged++);
    if (err == 0)
        err = base_open(j, &base);
    if (err == 0)
        err = vfs_open_beneath(base, staged, FILE_WRITE | FILE_CREATE | FILE_EXCLUSIVE, &f);
    if (err == 0) {
        long n = vfs_write(f, j->report, j->report_used);
        vfs_close(f);
        err = n == (long)j->report_used ? vfs_sync_path(j->into) : n < 0 ? (int)n : -ENOSPC;
        if (err == 0)
            err = put_in_place(base, staged, REPORT_NAME);
        if (err < 0)
            vfs_unlink_beneath(base, staged);
    }
    base_close(j, base);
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

/*
 * The staging folder, ready and empty, before the first copy: 0, or why
 * not (said). Made when missing; anything else with its name (a file, a
 * link) is not recover's and is left alone. Leftovers of a run that was
 * cut off are deleted - except on FAT and exFAT (the top).
 */
static int staging_ready(struct job *j, const char *device)
{
    struct vfs_file *base, *dir = NULL;
    char *where = kmalloc(FILE_PATH_MAX);
    struct file_entry *e = kmalloc(sizeof *e);
    int err = where == NULL || e == NULL ? -ENOMEM : base_open(j, &base);
    if (err < 0) {
        kfree(where);
        kfree(e);
        kprintf("recover: can't get %s ready: %s\n", j->into, error_name(err));
        return err;
    }
    dest_path(j, STAGING, where);
    struct file_info info;
    err = vfs_stat_beneath(base, STAGING, false, &info);
    if (err == -ENOENT) {
        err = vfs_mkdir_beneath(base, STAGING, 0);
        if (err < 0)
            kprintf("recover: can't make %s: %s\n", where, error_name(err));
        goto out;
    }
    if (err == 0 && info.type != FILE_TYPE_DIR) {
        kprintf("recover: %s is not recover's own folder (it is %s). Nothing was copied; move "
                "it away, then run the same command again.\n", where,
                info.type == FILE_TYPE_LINK ? "a symbolic link" : "not a folder");
        err = -EEXIST;
        goto out;
    }
    if (err == 0)
        err = vfs_open_beneath(base, STAGING, FILE_READ | FILE_DIRECTORY | FILE_NOFOLLOW, &dir);
    /* Leftovers: counted first, deleted only where that is safe. */
    uint64_t left = 0, others = 0;
    int r = 0;
    while (err == 0 && (r = vfs_readdir(dir, e)) == 1)
        if (strcmp(e->name, ".") != 0 && strcmp(e->name, "..") != 0)
            *(e->type == FILE_TYPE_FILE || e->type == FILE_TYPE_LINK ? &left : &others) += 1;
    if (err == 0 && r < 0)
        err = r;
    if (err == 0 && others > 0) {
        kprintf("recover: %s holds folders recover never makes there. Nothing was copied; "
                "move them away, then run the same command again.\n", where);
        err = -EEXIST;
    } else if (err == 0 && left > 0 && j->fat_like) {
        kprintf("recover: %s holds %lu unfinished cop%s from a run that was cut off (a pulled "
                "cable or a power cut). On this kind of disk such a cut can leave one file "
                "under two names, so they are not deleted blindly. Nothing was copied.\n"
                "  Check the disk first ('fsck %s repair'), then delete that folder ('rm -r "
                "%s') and run the same command again.\n", where, (unsigned long)left,
                left == 1 ? "y" : "ies", device[0] ? device : "DEVICE", where);
        err = -EEXIST;
    } else if (err == 0 && left > 0) {
        /* A file system whose renames can't be cut half way: safe. */
        char rel[FILE_NAME_MAX + sizeof STAGING + 2];
        vfs_close(dir);
        dir = NULL;
        err = vfs_open_beneath(base, STAGING, FILE_READ | FILE_DIRECTORY | FILE_NOFOLLOW, &dir);
        while (err == 0 && (r = vfs_readdir(dir, e)) == 1) {
            if (strcmp(e->name, ".") == 0 || strcmp(e->name, "..") == 0)
                continue;
            ksnprintf(rel, sizeof rel, STAGING "/%s", e->name);
            err = vfs_unlink_beneath(base, rel);
        }
        if (err == 0 && r < 0)
            err = r;
        if (err == 0)
            kprintf("  (%lu unfinished cop%s from a run that was cut off: deleted)\n",
                    (unsigned long)left, left == 1 ? "y" : "ies");
        else
            kprintf("recover: can't empty %s: %s\n", where, error_name(err));
    } else if (err < 0) {
        kprintf("recover: can't look into %s: %s\n", where, error_name(err));
    }
out:
    if (dir != NULL)
        vfs_close(dir);
    base_close(j, base);
    kfree(where);
    kfree(e);
    return err;
}

/* The staging folder away at the end, when empty (it is, unless DEST
 * failed: then it waits for the next run). */
static void staging_done(struct job *j)
{
    struct vfs_file *base;
    if (base_open(j, &base) == 0) {
        vfs_rmdir_beneath(base, STAGING);
        base_close(j, base);
    }
}

/* The physical disk under the volume of `device` ("" - a volume in
 * memory - or a device gone: NULL), with a reference (block_put) that is
 * given back as soon as the two sides are compared: a run never holds a
 * disk (unplugging one waits for its references, block_unregister). */
static struct block_device *physical_of(const char *device, struct block_device **held)
{
    *held = device[0] != '\0' ? block_get(device) : NULL;
    return *held != NULL ? block_physical_disk(*held) : NULL;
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

static void run(const char *typed_from, const char *typed_into, bool partial);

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
    if (!shell_is_root()) {
        kprintf("recover: only root recovers files ('sudo recover ...')\n");
        return;
    }
    if (__atomic_exchange_n(&running, true, __ATOMIC_ACQ_REL)) {
        kprintf("recover: another recover is running (at the console or in another window); "
                "run this one when it has ended\n");
        return;
    }
    run(words[partial ? 1 : 0], words[partial ? 2 : 1], partial);
    __atomic_store_n(&running, false, __ATOMIC_RELEASE);
}

static void run(const char *typed_from, const char *typed_into, bool partial)
{
    char *from = kmalloc(FILE_PATH_MAX), *into = kmalloc(FILE_PATH_MAX),
         *to = kmalloc(FILE_PATH_MAX), *real_from = kmalloc(FILE_PATH_MAX),
         *real_into = kmalloc(FILE_PATH_MAX), *skip = kmalloc(FILE_PATH_MAX),
         *real_to = kmalloc(FILE_PATH_MAX), *name = kmalloc(FILE_NAME_MAX);
    struct job *j = kzalloc(sizeof *j);
    struct block_device *src_held = NULL, *dst_held = NULL;
    struct names top = { 0 };
    int hold = -1;                      /* power_hold's */
    if (from == NULL || into == NULL || to == NULL || real_from == NULL || real_into == NULL ||
        skip == NULL || real_to == NULL || name == NULL || j == NULL) {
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
    if (dst_fs.read_only) {
        kprintf("recover: %s is read-only (a USB stick needs the boot menu entry \"rescue "
                "console, writing to USB disks\")\n", into);
        goto out;
    }
    /* The same physical disk - a partition of it, or an encrypted volume
     * on it - is never written. */
    struct block_device *src_disk = physical_of(src_fs.device, &src_held),
                        *dst_disk = physical_of(dst_fs.device, &dst_held);
    bool same_disk = src_disk != NULL && src_disk == dst_disk;
    if (same_disk)
        kprintf("recover: %s and %s are both on the disk %s: a disk being rescued is never "
                "written; copy onto another disk\n", from, into, src_disk->name);
    block_put(src_held);
    block_put(dst_held);
    src_held = dst_held = NULL;
    if (same_disk)
        goto out;
    /* Where both really are (links in the paths taken), for DEST inside
     * SOURCE (passed by) and SOURCE inside what DEST would get (refused). */
    if (vfs_realpath(from, true, real_from) < 0 || vfs_realpath(into, true, real_into) < 0) {
        kprintf("recover: can't tell where %s and %s are\n", from, into);
        goto out;
    }
    j->dest_fat32 = strncmp(dst_fs.type, "fat", 3) == 0;     /* FAT32, 16 or 12 */
    j->fat_like = j->dest_fat32 || strcmp(dst_fs.type, "exfat") == 0;
    j->dest_links = !j->fat_like;
    j->block = dst_fs.block_size;
    /* SOURCE's own name in DEST: by the same rule as every other name, the
     * names recover keeps for itself there taken first. */
    top.fold = j->fat_like;
    const char *why;
    if (names_take(&top, name_key(STAGING, top.fold)) < 0 ||
        names_take(&top, name_key(REPORT_NAME, top.fold)) < 0 ||
        dest_name(j, &top, strcmp(from, "/") == 0 ? "root" : last_name(from), name, &why) < 0) {
        kprintf("recover: out of memory\n");
        goto out;
    }
    if ((size_t)ksnprintf(to, FILE_PATH_MAX, "%s%s%s", into, strcmp(into, "/") == 0 ? "" : "/",
                          name) >= FILE_PATH_MAX) {
        kprintf("recover: the path is too long\n");
        goto out;
    }
    /* SOURCE inside (or equal to) what DEST would get: the copy would land
     * on the source itself. */
    if (vfs_realpath(to, false, real_to) < 0) {
        kprintf("recover: can't tell where %s is\n", to);
        goto out;
    }
    size_t rt = strlen(real_to), rf = strlen(real_from);
    if (strncmp(real_from, real_to, rt) == 0 && (real_from[rt] == '\0' || real_from[rt] == '/')) {
        kprintf("recover: %s would be copied onto itself (%s); copy it into another folder\n",
                from, to);
        goto out;
    }
    /* DEST inside SOURCE: the walk passes it by - DEST itself where it is
     * a folder in SOURCE (`recover / /disk1`: never the stick onto
     * itself), the copy's own folder where DEST is SOURCE. Spelled as the
     * walk spells SOURCE's paths (`from`, then the names below it). */
    bool from_is_root = strcmp(real_from, "/") == 0;
    const char *from_text = strcmp(from, "/") == 0 ? "" : from;
    if (src_info.type == FILE_TYPE_DIR) {
        size_t made = 0;
        if (strcmp(real_into, real_from) == 0) {
            made = ksnprintf(skip, FILE_PATH_MAX, "%s/%s", from_text, name);
            j->own_at = from;
        }
        else if (from_is_root || (strncmp(real_into, real_from, rf) == 0 && real_into[rf] == '/'))
            made = ksnprintf(skip, FILE_PATH_MAX, "%s%s", from_text,
                             real_into + (from_is_root ? 0 : rf));
        else
            skip[0] = '\0';
        if (made >= FILE_PATH_MAX) {
            kprintf("recover: the path is too long\n");
            goto out;
        }
        if (skip[0] != '\0')
            j->skip = skip;
    }
    j->a = kmalloc(CHUNK);
    j->b = kmalloc(CHUNK);
    j->report = kmalloc(REPORT_MAX);
    if (j->a == NULL || j->b == NULL || j->report == NULL) {
        kprintf("recover: out of memory\n");
        goto out;
    }
    j->mark = shell_break_mark();

    /* 1. The plan (one DEST base held through it). */
    if ((err = vfs_open(into, FILE_READ | FILE_DIRECTORY | FILE_NO_LINKS, &j->held)) < 0) {
        shell_fail("recover", "open", into, err);
        j->held = NULL;
        goto out;
    }
    char *shown_from = kmalloc(SHOWN_MAX);
    if (shown_from != NULL)
        shown(from, shown_from, SHOWN_MAX);
    kprintf("Looking at %s ...\n", shown_from != NULL ? shown_from : from);
    j->planning = true;
    if (src_info.type == FILE_TYPE_DIR)
        tree(j, from, name, 0);
    else
        file(j, from, name, src_info.size);
    j->planning = false;
    vfs_close(j->held);
    j->held = NULL;
    if (j->stopped) {
        kprintf("Stopped; nothing was copied.\n");
        kfree(shown_from);
        goto out;
    }
    if (j->source_gone) {
        kprintf("recover: %s disappeared while it was being looked at (unplugged or "
                "unmounted?). Nothing was copied.\n", from);
        kfree(shown_from);
        goto out;
    }
    kfree(shown_from);
    /* + the staging folder, the report, and a block per link (where DEST
     * holds them: a short ext4 link needs none, a long one does). */
    uint64_t need_bytes = j->need_bytes + j->stage_bytes + rounded(1, j->block) +
                          rounded(REPORT_MAX, j->block) +
                          (j->dest_links ? j->plan_links * rounded(1, j->block) : 0);
    char total[24], need[24], free_text[24];
    size_text(j->bytes, total, sizeof total);
    size_text(need_bytes, need, sizeof need);
    size_text(dst_fs.free_bytes, free_text, sizeof free_text);
    kprintf("%lu file%s in %lu folder%s, %s; to write: up to %s; free on %s: %s\n",
            (unsigned long)j->files, s_if(j->files), (unsigned long)j->folders,
            s_if(j->folders), total, need, dst_fs.device[0] ? dst_fs.device : into, free_text);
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
    /* The shutdown waits for the copy to stop (shell/power.h); taken
     * before the staging folder is made, so a refusal leaves nothing. */
    hold = power_hold("recover");
    if (hold < 0) {
        kprintf("recover: %s\n", hold == -ESHUTTINGDOWN ? "the computer is shutting down; nothing "
                "was copied" : "too much disk work at once; try again later");
        goto out;
    }
    if (staging_ready(j, dst_fs.device) < 0)
        goto out;
    j->shown = 0;

    /* 2. The copy. */
    struct cred me = cred_current();
    security_event(SECURITY_EVENT_RECOVERY, me.uid, 0, from, "recover %s -> %s: started%s",
                   from, into, partial ? " (--partial)" : "");
    if (why != NULL)
        say_renamed(j, from, name, why);
    kprintf("Copying into %s (Ctrl+C stops; the same command continues)\n", to);
    j->started = j->last_progress = timer_uptime_ms();
    if (src_info.type == FILE_TYPE_DIR)
        tree(j, from, name, 0);
    else
        file(j, from, name, src_info.size);
    if (!j->source_gone && j->fatal == 0 && !still_there(into, &j->dest))
        j->fatal = -ENODEV;
    if (j->fatal == 0 && vfs_sync_path(into) < 0)
        j->fatal = -EIO;
    progress(j, true);

    /* 3. What happened. */
    uint64_t skipped = j->failed + j->too_big + j->links + j->skipped_folders;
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
    else if (j->renamed > 0)
        how = "Complete, with names changed";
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
    if (j->skipped_folders > 0)
        kprintf(" (%lu folder%s, and all in %s)", (unsigned long)j->skipped_folders,
                s_if(j->skipped_folders), j->skipped_folders == 1 ? "it" : "them");
    if (j->relinked > 0)
        kprintf(", %lu symbolic link%s replaced (%s pointed elsewhere)",
                (unsigned long)j->relinked, s_if(j->relinked), j->relinked == 1 ? "it" : "they");
    if (j->renamed > 0)
        kprintf(", %lu renamed (this disk can't hold %s name%s)", (unsigned long)j->renamed,
                j->renamed == 1 ? "its" : "their", j->renamed == 1 ? "" : "s");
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
    if (skipped + missed + j->relinked + j->renamed > 0) {
        int saved = j->fatal == -ENODEV ? -ENODEV : save_report(j);
        if (saved == 0)
            kprintf("The list of what was skipped%s: %s/" REPORT_NAME "%s\n",
                    j->relinked + j->renamed > 0 ? ", replaced or renamed" : "",
                    strcmp(into, "/") == 0 ? "" : into,
                    j->report_full ? " (the first part of it: the list was too long)" : "");
        else
            kprintf("Report could not be saved (%s): " REPORT_NAME " was not written; "
                    "what was skipped is listed above (the first %u).\n", error_name(saved),
                    SHOWN_FAILURES);
    }
    if (j->fatal != -ENODEV)
        staging_done(j);
    security_event(SECURITY_EVENT_RECOVERY, me.uid, 0, from,
                   "recover %s -> %s: %s, %lu copied, %lu already there, %lu skipped, "
                   "%lu not listed, %lu links replaced, %lu renamed", from, into, how,
                   (unsigned long)j->done_files, (unsigned long)j->same_files,
                   (unsigned long)skipped, (unsigned long)missed, (unsigned long)j->relinked,
                   (unsigned long)j->renamed);
out:
    power_release(hold);
    if (j != NULL) {
        if (j->held != NULL)
            vfs_close(j->held);
        kfree(j->a);
        kfree(j->b);
        kfree(j->report);
    }
    names_free(&top);
    block_put(src_held);
    block_put(dst_held);
    kfree(j);
    kfree(from);
    kfree(into);
    kfree(to);
    kfree(real_from);
    kfree(real_into);
    kfree(skip);
    kfree(real_to);
    kfree(name);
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
