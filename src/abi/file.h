/*
 * abi/file.h - files and directories: the definitions shared by the kernel
 * (fs/vfs.h) and user programs (the SYS_FILE_* system calls).
 */
#ifndef ABI_FILE_H
#define ABI_FILE_H

#include <stdint.h>

#define FILE_PATH_MAX   256         /* a whole path, including the '\0'      */
#define FILE_NAME_MAX   256         /* one name (FAT allows 255 characters)  */

/* How to open (combine with |). */
#define FILE_READ       (1u << 0)
#define FILE_WRITE      (1u << 1)
#define FILE_CREATE     (1u << 2)   /* create the file if it doesn't exist   */
#define FILE_TRUNCATE   (1u << 3)   /* empty it first (needs FILE_WRITE)     */
#define FILE_APPEND     (1u << 4)   /* every write goes to the end           */
#define FILE_EXCLUSIVE  (1u << 5)   /* with FILE_CREATE: fail if it exists   */
#define FILE_DIRECTORY  (1u << 6)   /* it must be a directory (to list it)   */
#define FILE_NOFOLLOW   (1u << 7)   /* fail with -ELOOP if the last part of
                                     * the path is a symbolic link           */
/* K246: a new file WITHOUT A NAME in the folder `path` names - Linux's
 * O_TMPFILE, which musl's memfd_create needs. It is made and opened in
 * one step under the file system's lock, so no other program can ever
 * see or open it by a name; it is freed with its last open (a mapping
 * holds one). Owned by the caller, mode 0600. Needs FILE_WRITE (FILE_READ
 * may be added; nothing else): -EINVAL otherwise. Only where names of
 * open files may go (/dev/shm): -EINVAL elsewhere too, -ENOTDIR if
 * `path` is not a folder, -EACCES without write and search permission on
 * it, -ENOSPC at the file system's limits. */
#define FILE_UNNAMED    (1u << 8)
/* K4 (docs/TRANSFERS.md, verify): every read of this open comes from the
 * disk itself - around the page cache and the block cache - so a copy can
 * be checked as it really landed, not as it sits in RAM. Only with
 * FILE_READ (and FILE_NOFOLLOW): -EINVAL otherwise. Data still waiting in
 * a cache to be written is not seen (sync first: that is the point).
 * Slower than a normal read; for checking, not for everyday use. On a
 * file system in RAM (no disk) it reads the RAM. The file's DATA comes
 * from the disk; where it lies (FAT, extents) the file system knows from
 * its cached bookkeeping. FAT, exFAT and ext4 support it; on another file
 * system on a disk the open is -ENOSYS. Never mapped (-EINVAL). */
#define FILE_FROM_MEDIA (1u << 9)
/* A folder opened as a BASE for confined lookups (FILE_BENEATH_*) in which
 * no link is ever followed, on the way or at the end: every lookup
 * through this handle that meets a link fails with -ELOOP (Linux's
 * RESOLVE_NO_SYMLINKS, kept on the handle so whoever it is passed to
 * keeps the rule). For programs that walk a tree by the names they listed
 * themselves (a copy, a tree delete): a folder of the tree swapped for a
 * link by someone else then fails instead of leading elsewhere. Only on a
 * folder opened with FILE_READ | FILE_DIRECTORY, nothing that writes:
 * -EINVAL otherwise. */
#define FILE_NO_LINKS   (1u << 10)
#define FILE_OPEN_FLAGS 0x7FFu
/* (Bit 11 is FILE_SAME_AS, below: confined opens only.)
 * A file this open CREATES is made private - mode 0600, its owner's alone
 * - in the same step, under the file system's lock, so no other program
 * can open it before its mode is set (audit 9, K1013: a file made then
 * chmod'ed left a moment in which another account could open it, in /tmp
 * or /dev/shm, and keep the open). Only with FILE_CREATE (-EINVAL
 * otherwise); an existing file is opened as it is. Where a file system
 * keeps no rights per file (FAT, exFAT: the place decides), the file has
 * its place's rights. musl's open(O_CREAT) passes it, then sets the mode
 * asked for: a file starts private and only ever widens. An app interface
 * addition: FILE_OPEN_FLAGS (frozen) doesn't hold it, FILE_OPEN_FLAGS_ALL
 * does. SYS_DIR_CREATE and FILE_BENEATH_MKDIR take it too (K1459, v1.8):
 * the folder is 0700 before anyone can open it. */
#define FILE_PRIVATE    (1u << 12)
#define FILE_OPEN_FLAGS_ALL (FILE_OPEN_FLAGS | FILE_PRIVATE)

#define FILE_TYPE_FILE  1
#define FILE_TYPE_DIR   2
#define FILE_TYPE_LINK  3           /* a symbolic link (see LINKS below)     */
#define FILE_TYPE_DEVICE 4          /* /dev/null, /dev/zero, /dev/random,
                                     * /dev/urandom (fs/devfs.c): never
                                     * mapped, size 0                        */

#define FILE_ATTR_READ_ONLY (1u << 0)
#define FILE_ATTR_HIDDEN    (1u << 1)
#define FILE_ATTR_SYSTEM    (1u << 2)

/*
 * PERMISSIONS - the Unix way. Every file and directory has an OWNER (a
 * user id), a GROUP (a group id) and a MODE: three sets of three bits,
 *
 *        owner   group   others          e.g. 0644 = rw- r-- r--
 *        r w x   r w x   r w x                0755 = rwx r-x r-x
 *
 * r = read the file / list the directory
 * w = change the file / create, delete, rename entries in the directory
 * x = run the file as a program / make the directory the working one
 *
 * The first set that applies to a program counts: the owner's if it runs
 * as the owner, else the group's if it is in the group, else the others'.
 * root (user id 0) may read and write everything; it may run a file only
 * if some x bit is set. STICKY on a directory (like /tmp): anyone with w
 * may create entries, but only an entry's owner (or the directory's, or
 * root) may delete or rename it.
 *
 * Directories are passed through without checking their x bit on the way
 * (like Windows' "bypass traverse checking", given to everyone): only the
 * file asked for and the directory that holds it are checked.
 *
 * Where a filesystem can't store owners (FAT32), every file belongs to
 * the volume's owner, and only "read-only" (no w at all) is kept per file
 * - FAT's own read-only attribute, which Windows shows too.
 */
#define FILE_MODE_STICKY    01000u
#define FILE_MODE_OWNER_R   0400u
#define FILE_MODE_OWNER_W   0200u
#define FILE_MODE_OWNER_X   0100u
#define FILE_MODE_GROUP_R   0040u
#define FILE_MODE_GROUP_W   0020u
#define FILE_MODE_GROUP_X   0010u
#define FILE_MODE_OTHER_R   0004u
#define FILE_MODE_OTHER_W   0002u
#define FILE_MODE_OTHER_X   0001u
#define FILE_MODE_ALL_W     0222u
#define FILE_MODE_BITS      01777u      /* everything chmod may set       */

/*
 * LINKS (SYS_LINK, abi/syscall.h). A SYMBOLIC LINK is a small entry that
 * holds the text of another path, its TARGET. Using the link uses what
 * the target names: a relative target ("../a") counts from the folder the
 * link is in, an absolute one from "/". At most LINK_FOLLOW_MAX links are
 * followed in one path (-ELOOP after that: a loop). The last part of a
 * path is followed, except by FILE_NOFOLLOW, LINK_LSTAT, LINK_READ,
 * deleting and renaming - those act on the link itself. A link's own
 * mode is always 0777: what counts is the target's. chmod and chown
 * follow the link.
 *
 * In a sticky folder anyone can write (like /tmp), a link is followed
 * only if it belongs to whoever follows it or to the folder's owner -
 * someone else's link there can't send you (or root) somewhere you did
 * not mean to go (-EACCES; Linux's "protected symlinks").
 *
 * A HARD LINK is a second name for the same file: same contents, same
 * owner and mode, kept until its last name is deleted. Only for files,
 * never folders (-EPERM), on the same file system (-EXDEV), and only of a
 * file you own or may both read and write (-EPERM; Linux's "protected
 * hardlinks"). struct file_info's `links` counts the names.
 *
 * A file system that can't store links (FAT32, exFAT, NTFS, the boot
 * image) refuses to make them: -EPERM.
 */
#define LINK_FOLLOW_MAX 40

#define SEEK_SET 0                  /* from the start                        */
#define SEEK_CUR 1                  /* from the current position             */
#define SEEK_END 2                  /* from the end                          */

struct file_info {
    uint32_t type;
    uint32_t attributes;
    uint64_t size;
    int64_t  modified;              /* seconds since 1970 (0 = unknown)      */
    int64_t  created;
    uint32_t mode;                  /* FILE_MODE_* bits                      */
    uint32_t uid;                   /* owner                                 */
    uint32_t gid;                   /* group                                 */
    uint32_t links;                 /* how many names it has (hard links);
                                     * 1 on file systems without them     */
};

/* SYS_FILE_REPLACE's flags and what EXPECT compares: the size (struct
 * file_info's) and the modified time to the nanosecond (struct
 * file_times' modified and modified_ns, as FILE_TIMES_GET or FGET gave
 * them); `reserved` must be 0. A format keeps only the time it can hold
 * (FAT: 2 seconds, exFAT: 10 ms), so EXPECT there is as fine as that:
 * the size and that time are what a person deciding sees, and a file
 * rewritten to the same size within the same tick passes. abi/syscall.h,
 * SYS_FILE_REPLACE. */
#define FILE_REPLACE_NOFOLLOW  0x1u
#define FILE_REPLACE_EXPECT    0x2u
#define FILE_REPLACE_KNOWN     (FILE_REPLACE_NOFOLLOW | FILE_REPLACE_EXPECT)
struct file_replace_expect {
    uint64_t size;
    int64_t  modified;
    uint32_t modified_ns;
    uint32_t reserved;
};

/*
 * BENEATH (SYS_FILE_BENEATH, K3): what to do with `path` below the folder
 * handle `base` (opened with FILE_READ). The last part of `path` is never
 * followed, except by OPEN without FILE_NOFOLLOW and STAT or DETAILS with
 * b = 1.
 *   OPEN     a = FILE_* open flags (not FILE_UNNAMED), b = 0; or with
 *            FILE_SAME_AS in a, b = the handle of an open file: the file
 *            reached must be that very file (same file system, same
 *            file), else -ESTALE and nothing stays open (K811: a check
 *            reads back what it wrote, not whatever holds the name now);
 *            not with FILE_CREATE, FILE_TRUNCATE or FILE_EXCLUSIVE (-EINVAL)
 *                                                          -> a handle
 *   STAT     a = struct file_info *, b = 1 follow / 0 not  -> 0
 *   MKDIR    a = 0 or FILE_PRIVATE (the folder 0700 from the first
 *            moment, as SYS_DIR_CREATE's flags; K1459, an app interface
 *            addition for v1.8), b = 0                    -> 0
 *   UNLINK   a = 0, b = 0 or struct file_replace_expect * (a file or a
 *            link; the base: -EBUSY); with b, `path` must still be the
 *            file *b describes (size, modified to the nanosecond), judged
 *            under the volume's lock with the removal: else -ESTALE (also
 *            when gone), -ELOOP for a link, nothing changes (K820: an undo
 *            removes only the file it checked). Or a = FILE_UNLINK_LINK
 *            with b: `path` must still be a symbolic link whose target is
 *            b's size bytes long (the times not compared), judged so -
 *            else -ESTALE; what replacing a link at a copy's destination
 *            removes, so a file swapped in after the look is never
 *            removed (K1453, an app interface addition for v1.8)  -> 0
 *   RMDIR    a = b = 0 (an empty folder)                   -> 0
 *   RENAME   a = const char *to (below base too), b = 0 or struct
 *            file_replace_expect *: `path` must be that file, as UNLINK's
 *            b (K820); never replaces (-EEXIST)            -> 0
 *   REPLACE  a = const char *to, b = struct file_replace_expect * or 0:
 *            SYS_FILE_REPLACE with FILE_REPLACE_NOFOLLOW (and EXPECT when
 *            b is given)                                  -> 0
 *   SYMLINK  a = const char *target (any text, as SYS_FILE_SYMLINK), b = 0:
 *            a new link at `path`                         -> 0
 *   READLINK a = char *out, b = its size: the link's target and its '\0'
 *            (-ERANGE if it doesn't fit; as LINK_READ)    -> the length
 *   CHMOD    a = the FILE_MODE_* bits, b = 0 (a link: -ELOOP) -> 0
 *   DETAILS  a = struct file_details *, b = 1 follow / 0 not: STAT with
 *            every time to the nanosecond (as FILE_TIMES_STAT) -> 0
 *   CHOWN    a = uid, b = gid: root only (-EPERM), as SYS_CHOWN (-EINVAL
 *            for an account or group that doesn't exist, -ENOSYS where the
 *            volume keeps no owners), but a link: -ELOOP - so a saver
 *            running as root gives its temporary to the old file's owner
 *            without following a link someone swapped in by that name
 *            meanwhile (audit 14: SYS_CHOWN follows)      -> 0
 *   RIGHTS   a = const struct file_rights *, b = the handle of an open
 *            file: the owner and mode of `path`, set under the volume's
 *            lock only if `path` is that very file (same file system,
 *            same file, as FILE_SAME_AS; else -ESTALE, nothing changed;
 *            a link: -ELOOP or -ESTALE). The owner part is root only
 *            (-EPERM) and checked as SYS_CHOWN, the mode part as
 *            SYS_CHMOD. A part the volume keeps nothing of (FAT and exFAT
 *            keep no owners) is left out; -ENOSYS only when no part asked
 *            for could be set. A saver gives its still-open temporary the
 *            old file's rights without a window in which another account
 *            that writes the folder could put a hard link to some other
 *            file at that name and have root's chown applied to it (fresh
 *            review of audit 14, F1; an app interface addition, v1.8)
 *                                                          -> 0
 * Arguments an op doesn't use must be 0 (-EINVAL).
 */
#define FILE_BENEATH_OPEN     1u
/* With FILE_BENEATH_OPEN only (never a plain open: not in FILE_OPEN_FLAGS). */
#define FILE_SAME_AS          (1u << 11)
#define FILE_BENEATH_STAT     2u
#define FILE_BENEATH_MKDIR    3u
#define FILE_BENEATH_UNLINK   4u
/* FILE_BENEATH_UNLINK's a: only a link, as b describes it (K1453, v1.8). */
#define FILE_UNLINK_LINK      1u
#define FILE_BENEATH_RMDIR    5u
#define FILE_BENEATH_RENAME   6u
#define FILE_BENEATH_REPLACE  7u
#define FILE_BENEATH_SYMLINK  8u
#define FILE_BENEATH_READLINK 9u
#define FILE_BENEATH_CHMOD    10u
#define FILE_BENEATH_DETAILS  11u
#define FILE_BENEATH_CHOWN    12u     /* audit 14: an app interface addition */
#define FILE_BENEATH_RIGHTS   13u     /* audit 14's fresh review (F1): v1.8 */

/* FILE_BENEATH_RIGHTS' request: FILE_RIGHTS_KEEP in a field leaves that
 * part as it is (uid and gid: as chown's -1; both KEEP: no owner change;
 * one KEEP: that one stays). At least one part must change; `reserved`
 * must be 0 (-EINVAL). */
#define FILE_RIGHTS_KEEP      0xffffffffu
struct file_rights {
    uint32_t mode;                  /* FILE_MODE_BITS, or FILE_RIGHTS_KEEP   */
    uint32_t uid;                   /* or FILE_RIGHTS_KEEP                   */
    uint32_t gid;                   /* or FILE_RIGHTS_KEEP                   */
    uint32_t reserved;
};
_Static_assert(sizeof(struct file_rights) == 16, "struct file_rights is ABI");

/*
 * FILE TIMES (SYS_FILE_TIMES, K236). struct file_info has only seconds of
 * the modification and creation times; this call gives all four times
 * with their nanoseconds, and sets the first two (utimensat, futimens,
 * touch):
 *
 *   FILE_TIMES_GET   (const char *path, struct file_times *out, flags)
 *   FILE_TIMES_FGET  (int handle, struct file_times *out, 0)
 *   FILE_TIMES_SET   (const char *path, const struct file_times *in, flags)
 *   FILE_TIMES_FSET  (int handle, const struct file_times *in, 0)
 *   FILE_TIMES_STAT  (const char *path, struct file_details *out, flags)
 *   FILE_TIMES_FSTAT (int handle, struct file_details *out, 0)
 *
 * STAT/FSTAT are the file's details (as SYS_FILE_STAT, or LINK_LSTAT with
 * FILE_TIMES_NOFOLLOW, and SYS_FILE_FSTAT) and GET/FGET's times together,
 * from one walk of the path: what a C library's stat needs (K236 review:
 * musl's stat had made two calls, two walks).
 *
 * flags: FILE_TIMES_NOFOLLOW - a link as the path's last part is itself
 * meant (GET describes the link; SET refuses with -ELOOP: a link's own
 * times can't be set). FGET works on any handle of an open file or
 * folder, FSET on one with the right to write (opened FILE_WRITE: -EPERM
 * otherwise, "now" included - a handle is a grant, and one given to read,
 * as the file chooser's, changes nothing; a folder's times are set by
 * its path); both even when the file's name was removed meanwhile. A
 * file moved since it was opened is judged by the security store's
 * guard and an agent's grants by the name it was opened by. The fifth
 * argument must be 0 (-EINVAL).
 *
 * SET takes `accessed`/`accessed_ns` and `modified`/`modified_ns`. An
 * _ns of FILE_TIME_NOW means "now" (the seconds are ignored), of
 * FILE_TIME_OMIT "leave it" (likewise); otherwise it must be below
 * 1,000,000,000 (-EINVAL). `changed`, `created`, `kept` and `reserved`
 * must be 0. Setting anything moves the change time to now. WHO: the
 * file's owner or root may set any times; setting both to now (or one to
 * now and the other left) is also allowed to whoever may write the file
 * (-EPERM / -EACCES otherwise, as on Unix). The security store refuses
 * everyone but its service (-EPERM); a read-only volume -EROFS; a file
 * system that keeps no times (the boot image, devices; the root folder
 * of FAT32 and exFAT, which has no entry to keep them in) -ENOSYS.
 *
 * WHAT EACH FILE SYSTEM KEEPS (GET's `kept` says, a FILE_TIME_* bit per
 * time actually stored; the others are filled from what is, so every
 * field holds something sensible):
 *   RAM file system   all four, to the nanosecond
 *   ext4              all four, to the nanosecond, 1901-2446; an
 *                     immutable file none (-EPERM), an append-only one
 *                     only "now" (-EPERM for a time of one's choosing)
 *   FAT32             modified (2 s steps), created (10 ms), accessed
 *                     (the day only); 1980-2107, anything else -EINVAL;
 *                     no change time (shown as the modified time)
 *   exFAT             modified and created (10 ms), accessed (2 s);
 *                     1980-2107, else -EINVAL; no change time
 *   NTFS              read-only: GET only (the modified time)
 * A time the format rounds is stored rounded down; GET shows what was
 * stored.
 *
 * ACCESS TIMES are never moved by reading (as Linux's "noatime"): a read
 * costs no write, flash media wear less, and when a file was last looked
 * at is not recorded behind its owner's back. A new file's access time is
 * its creation time; after that only SET moves it.
 */
#define FILE_TIMES_GET      0u
#define FILE_TIMES_FGET     1u
#define FILE_TIMES_SET      2u
#define FILE_TIMES_FSET     3u
#define FILE_TIMES_STAT     4u              /* (path, struct file_details *, flags) */
#define FILE_TIMES_FSTAT    5u              /* (handle, struct file_details *, 0)   */
#define FILE_TIMES_NOFOLLOW (1u << 0)

#define FILE_TIME_NOW       0x3FFFFFFFu     /* in an _ns: now (Linux's UTIME_NOW)   */
#define FILE_TIME_OMIT      0x3FFFFFFEu     /* in an _ns: unchanged (UTIME_OMIT)    */

#define FILE_TIME_ACCESSED  (1u << 0)       /* `kept` bits                           */
#define FILE_TIME_MODIFIED  (1u << 1)
#define FILE_TIME_CHANGED   (1u << 2)
#define FILE_TIME_CREATED   (1u << 3)

struct file_times {
    int64_t  accessed;              /* seconds since 1970, as file_info's   */
    int64_t  modified;
    int64_t  changed;               /* the metadata's last change (ctime)   */
    int64_t  created;
    uint32_t accessed_ns, modified_ns, changed_ns, created_ns;
    uint32_t kept;                  /* GET: FILE_TIME_* stored; SET: 0      */
    uint32_t reserved;              /* 0                                    */
};
_Static_assert(sizeof(struct file_times) == 56, "struct file_times is ABI");

/* FILE_TIMES_STAT / FILE_TIMES_FSTAT: what SYS_FILE_STAT (LINK_LSTAT with
 * FILE_TIMES_NOFOLLOW) / SYS_FILE_FSTAT give and what GET / FGET give,
 * from one walk of the path - a C library's stat needs both. */
struct file_details {
    struct file_info  info;
    struct file_times times;
};
_Static_assert(sizeof(struct file_details) == 104, "struct file_details is ABI");

struct file_entry {                 /* one directory entry                   */
    char     name[FILE_NAME_MAX];
    uint32_t type;
    uint32_t attributes;
    uint64_t size;
    int64_t  modified;
    uint32_t mode;                  /* as in struct file_info                */
    uint32_t uid;
    uint32_t gid;
    uint32_t reserved;
};

struct fs_info {
    char     type[16];              /* "fat32", "ramfs", ...                 */
    char     label[32];             /* volume label, if any                  */
    uint64_t total_bytes;
    uint64_t free_bytes;
    uint32_t block_size;            /* allocation unit (FAT: the cluster)    */
    uint32_t read_only;
    char     device[16];            /* the disk it is on: "sata0p1", "usb0",
                                     * "nvme0"; "" for a volume in memory.
                                     * Says what KIND of drive it is (Files
                                     * calls a "usb..." one a USB drive)    */
};

/*
 * FILE LOCKS (SYS_LOCK) - advisory: they never stop a read or a write,
 * only another lock. A lock is held by an OPEN FILE (one file_open, and
 * every handle copied from it), not by a program: it goes when that open
 * is closed - its last handle, or the program's end - or when unlocked.
 * Like Linux's "open file description" locks (F_OFD_SETLK) and flock().
 *
 * With FILE_LOCK_PROCESS in `reserved` - the flags field, its v1 name
 * kept (K237) -, the lock is held by the
 * PROGRAM instead - classic POSIX locks, fcntl's F_SETLK: one program's
 * such locks never conflict with each other, whichever handle took them,
 * and closing ANY of the program's handles to the file drops all of its
 * FILE_LOCK_PROCESS locks on that file (as POSIX says, a trap for
 * libraries - which is why it is asked for, not the default). They also
 * go when the program ends. Locks of the two kinds held by one program
 * on one file are separate owners and conflict like any two. A QUERY
 * with the flag leaves the program's own POSIX locks out; without it,
 * the asking open's own.
 *
 * A lock covers the bytes [start, start + length) of a regular file;
 * length 0 means "to the end of the file and beyond", so start 0,
 * length 0 is the whole file (what flock() locks). SHARED locks (readers)
 * may overlap each other; an EXCLUSIVE one (a writer) overlaps no lock of
 * another open. Two opens of the same file see each other's locks, also
 * from different programs. One open's own locks never conflict: locking
 * part of its range again changes that part, splitting and merging as
 * needed. A shared lock needs the file open for reading, an exclusive one
 * for writing (-EBADF otherwise). Directories: -EISDIR.
 *
 *   SYS_LOCK(FILE_LOCK_TRY, handle, struct file_lock *lock)
 *       Lock (or FILE_LOCK_UNLOCK) at once, or -EAGAIN if another open
 *       holds a lock in the way.
 *   SYS_LOCK(FILE_LOCK_WAIT, handle, struct file_lock *lock, timeout_ms)
 *       The same, but wait for the way to clear; timeout_ms 0 waits as
 *       long as it takes. -ETIMEDOUT, -EINTR (a signal, Ctrl+C, a kill),
 *       -EDEADLK (the holder is itself waiting, through a chain of waits,
 *       for a lock this open holds).
 *   SYS_LOCK(FILE_LOCK_QUERY, handle, struct file_lock *lock)
 *       Who would stop this lock? Fills in the first lock in the way
 *       (type, start, length, the pid of the program that took it), or
 *       sets type to FILE_LOCK_UNLOCK if nothing would. Any open will do.
 *
 * A C library's fcntl(F_SETLK / F_SETLKW / F_GETLK, and the F_OFD_
 * ones) and flock() map onto this: l_whence is turned into an absolute
 * start first (SEEK_CUR, SEEK_END), and a negative l_len into the range
 * before l_start. l_pid of F_GETLK is our pid.
 *
 * -ENOLCK: too many locks (FILE_LOCKS_PER_PROCESS for one program,
 * FILE_LOCKS_MAX in all; a lock in the middle of another of a different
 * type costs two more). -EINVAL: an unknown operation or type, an
 * unknown flag, a range past FILE_LOCK_OFFSET_MAX.
 */
#define FILE_LOCK_TRY           0u
#define FILE_LOCK_WAIT          1u
#define FILE_LOCK_QUERY         2u

#define FILE_LOCK_UNLOCK        0u
#define FILE_LOCK_SHARED        1u
#define FILE_LOCK_EXCLUSIVE     2u

#define FILE_LOCK_PROCESS       1u      /* flags: held by the program (POSIX) */

#define FILE_LOCK_OFFSET_MAX    0x7fffffffffffffffull  /* the last byte a lock may cover */
#define FILE_LOCKS_PER_PROCESS  256     /* lock records one program may own  */
#define FILE_LOCKS_MAX          4096    /* lock records in the whole system  */

struct file_lock {
    uint32_t type;                  /* FILE_LOCK_UNLOCK / SHARED / EXCLUSIVE */
    uint32_t reserved;              /* the FLAGS (K237; v1's name kept):
                                     * FILE_LOCK_PROCESS, or 0 = an open's
                                     * lock, as for programs built before */
    uint64_t start;                 /* first byte                            */
    uint64_t length;                /* bytes; 0 = to the end and beyond      */
    int64_t  pid;                   /* QUERY: the holder's program (0: the
                                     * kernel); ignored otherwise           */
};
_Static_assert(sizeof(struct file_lock) == 32, "struct file_lock is ABI");

#endif
