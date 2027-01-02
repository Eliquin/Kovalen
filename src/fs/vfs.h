/*
 * vfs.h - the Virtual File System: one way to use files, whatever stores them.
 *
 * Programs and the shell say "open /disk/notes.txt". They don't know or care
 * that /disk is a FAT32 partition on a SATA disk, /tmp lives in RAM and
 * /bin holds the programs the bootloader loaded. The VFS finds out which
 * FILESYSTEM is MOUNTED where, and passes the request on:
 *
 *     /             ramfs  (a small tree in RAM: just the mount points)
 *     /bin          bootfs (the programs, read-only)
 *     /res          bootfs (icons and pictures, read-only)
 *     /tmp          ramfs  (temporary files, gone at reboot)
 *     /disk         fat32  (the first FAT32 partition found)
 *
 * PATHS are always absolute ("/disk/a/b.txt"). vfs_normalize() cleans
 * them up: "//disk/./a/../b" becomes "/disk/b". The longest matching
 * mount point wins: /disk/b goes to the FAT32 filesystem as "b".
 *
 * Each filesystem implements the operations in struct fs_ops. All its
 * operations are serialised by the VFS with the filesystem's lock, so a
 * filesystem driver never has to worry about two threads at once.
 *
 * OPEN FILES
 * vfs_open() returns a struct vfs_file: an open file or directory, with a
 * position. It is a kernel object (proc/object.h), so a user program can
 * hold it as a handle. Read/write/seek use the position; when the last
 * reference goes, the file is closed - and the advisory locks that open
 * held go with it (fs/lock.h, SYS_LOCK).
 *
 * A file that is open can't be deleted or renamed (-EBUSY) - like on
 * Windows. A filesystem with open files can't be unmounted.
 *
 * LINKS (abi/file.h): the VFS follows symbolic links, never a driver. A
 * path is first RESOLVED (vfs_realpath): each part, left to right, is
 * looked at; a link is replaced by its target and the walk starts again,
 * at most LINK_FOLLOW_MAX times. ".." is taken on the text, before that,
 * as it always was ("/a/link/.." is "/a"). The operation then gets the
 * resolved path, so every permission check, the execution policy and the
 * security store's guard see the real place, never the link's spelling.
 * Drivers treat a link as a leaf that is neither file nor folder: walking
 * through one is -ENOTDIR, opening one -ELOOP - so if a link appears
 * between resolving and the operation, the operation fails; it never
 * follows it.
 *
 * PERMISSIONS (abi/file.h): every operation is checked against the
 * calling thread's credentials (proc/cred.h) - opening for reading needs
 * r, for writing w, creating/deleting/renaming w on the directory, with
 * the sticky rule; -EACCES otherwise. The check is the VFS's: drivers only
 * report modes (stat) and store them (chmod, chown).
 */
#ifndef FS_VFS_H
#define FS_VFS_H

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include "abi/file.h"
#include "proc/object.h"
#include "sync/mutex.h"
#include "lib/list.h"

struct block_device;
struct filesystem;
struct vfs_file;
struct cred;

/* For fs_ops' open only, never from a program (outside FILE_OPEN_FLAGS):
 * the open is FILE_TRUNCATE's, and the VFS truncates the file to 0 right
 * after it (vfs_open). A driver may skip checks a file about to be
 * emptied doesn't need (FAT and exFAT: the cluster chain, K20). */
#define VFS_OPEN_EMPTYING (1u << 31)

/* What a filesystem driver provides. Paths given to it are RELATIVE to
 * its root, normalised, without leading '/': "" is the root itself,
 * "a/b.txt" a file in directory a. Called with the filesystem lock held. */
struct fs_ops {
    /* Open (and with FILE_CREATE, maybe create) path. Fill in file->node
     * (driver data), file->type and file->size_hint as needed. `flags`
     * never hold FILE_TRUNCATE: the VFS empties the file afterwards with
     * `truncate`, under the page cache's lock (vfs_open); such an open
     * gets VFS_OPEN_EMPTYING instead. */
    int  (*open)(struct filesystem *fs, const char *path, unsigned flags,
                 struct vfs_file *file);
    void (*close)(struct vfs_file *file);
    long (*read)(struct vfs_file *file, uint64_t offset, void *buffer, size_t size);
    /* Optional: called before each `read`, WITHOUT the file system's lock
     * and (from vfs_read) without the open file's own lock, for a device
     * that may have to wait before it can answer (devfs's random devices
     * wait for the generator's seed, K649): a wait under either lock
     * would hold every other file of the file system, or every other
     * user of the same open file (a sibling thread, a program it was
     * handed to) in a wait nobody can kill. 0 to go on to `read`, or an
     * error that the read returns (-EINTR). Called again before each
     * `read`, so it must be cheap once the device is ready. */
    int  (*read_wait)(struct vfs_file *file);
    /* true: `read` touches nothing the file system's lock guards (devfs:
     * its devices are fixed and keep no state), so vfs_pread_direct calls
     * it without that lock - a long read of /dev/urandom then never holds
     * up /dev/null, /dev/zero or a lookup in /dev (K649). */
    bool read_without_lock;
    /* true: its file reads take their data through block_read_file_data
     * (block.h), so FILE_FROM_MEDIA works (K4). A file system on a disk
     * without it refuses that flag (-ENOSYS); one in RAM needs none. */
    bool reads_from_media;
    long (*write)(struct vfs_file *file, uint64_t offset, const void *buffer, size_t size);
    int  (*truncate)(struct vfs_file *file, uint64_t size);
    /* Next directory entry after *cookie (0 = start), skipping "." and
     * "..". Returns 1 (and advances *cookie), 0 at the end, or an error. */
    int  (*readdir)(struct vfs_file *file, uint64_t *cookie, struct file_entry *out);
    /* true: a listing's cookie keeps its place when entries before it are
     * removed (FAT, exFAT: a removed entry stays a free slot; ext4: it
     * joins the one before) - a listing may go on after deleting names it
     * gave. false (the RAM file system: the cookie counts entries, and
     * those after a removed one move up): it would skip names. Only a
     * hint for speed (fs/tree.c, K521): tree.c ends with a pass from the
     * start either way. */
    bool listing_keeps_place;
    int  (*fstat)(struct vfs_file *file, struct file_info *out);

    int  (*stat)(struct filesystem *fs, const char *path, struct file_info *out);
    int  (*mkdir)(struct filesystem *fs, const char *path);
    int  (*unlink)(struct filesystem *fs, const char *path);     /* files       */
    int  (*rmdir)(struct filesystem *fs, const char *path);      /* empty dirs  */
    int  (*rename)(struct filesystem *fs, const char *from, const char *to);
    /* SYS_FILE_REPLACE (optional; NULL: -ENOSYS): the FILE `from` takes
     * the place of the FILE `to` in one step that a power cut cannot
     * leave half done - after a cut, `to` names the whole old file or
     * the whole new one, never nothing and never a mix. The VFS has
     * checked both are files and `to` exists; a `to` that is `from`
     * itself spelled in another case is a rename. Open files: as rename
     * (-EBUSY where the driver refuses it). Returns once the new name is
     * on the disk. See docs/SAFE_SAVING.md for how each driver does it. */
    int  (*replace)(struct filesystem *fs, const char *from, const char *to);
    /* Permissions (abi/file.h). The VFS has checked who may; the driver
     * stores what it can. NULL: the filesystem has no permissions to
     * change (-ENOSYS). New files and directories get the caller's
     * credentials (cred_current()) as owner, if the driver keeps owners. */
    int  (*chmod)(struct filesystem *fs, const char *path, uint32_t mode);
    /* SYS_FILE_TIMES (K236; abi/file.h, FILE TIMES), both optional. The
     * file is `path` - or the open `file` when path is NULL (its name may
     * be gone). `times`: all four times and which are kept (NULL: the VFS
     * fills them from stat). `set_times`: the VFS has checked the caller
     * and the values and put the clock's time in for FILE_TIME_NOW; an
     * _ns of FILE_TIME_OMIT leaves that time; `changed`/`changed_ns` is
     * now, for the change time (NULL: -ENOSYS); `kept` has a FILE_TIME_*
     * bit for each time the caller chose itself (not now, not left), for
     * a driver that allows only "now" on some files (ext4's append-only).
     * A time the format can't hold: -EINVAL, nothing changed. */
    int  (*times)(struct filesystem *fs, const char *path, struct vfs_file *file,
                  struct file_times *out);
    int  (*set_times)(struct filesystem *fs, const char *path, struct vfs_file *file,
                      const struct file_times *in);
    int  (*chown)(struct filesystem *fs, const char *path, uint32_t uid, uint32_t gid);
    /* Links (optional: NULL means the file system has none, and the VFS
     * answers -EPERM). stat reports a link as FILE_TYPE_LINK, its size the
     * target's length, and never follows it. symlink makes a link at path
     * holding `target` (owned by cred_current(), mode 0777; -EEXIST if
     * the name is taken). readlink copies the target with a '\0' into
     * out (`size` bytes, FILE_PATH_MAX is always enough) and returns its
     * length; -EINVAL if path is not a link. link gives the FILE at
     * `existing` the second name `path` (the VFS checked it is a file);
     * both names are the same node from then on (struct vfs_file's node:
     * the write-access table and the page cache tell files apart by it). */
    int  (*symlink)(struct filesystem *fs, const char *path, const char *target);
    int  (*readlink)(struct filesystem *fs, const char *path, char *out, size_t size);
    int  (*link)(struct filesystem *fs, const char *existing, const char *path);
    int  (*sync)(struct filesystem *fs);
    /* SYS_FILE_SYNC (optional; NULL: `sync` of the whole volume instead,
     * or nothing to write without one): what is cached of the one open
     * `file` - its data, its size, the directory entry or inode that
     * describes it, and what the volume needs to find them (FAT's table,
     * exFAT's bitmap, ext4's journal) - on the disk before it returns.
     * The block cache keeps no list of whose blocks are dirty, so a
     * driver may write more than this file's blocks; what it must not do
     * is the extra work of a volume sync (FSInfo, exFAT's VolumeDirty).
     * Never called on a read-only file system. */
    int  (*fsync)(struct vfs_file *file);
    /* The file's identity and change count (optional; NULL: this file
     * system has none, and vfs_file_stamp says -ENOSYS). See struct
     * vfs_stamp. */
    int  (*stamp)(struct vfs_file *file, uint64_t *identity, uint64_t *changes);
    int  (*statfs)(struct filesystem *fs, struct fs_info *out);
    /* Last step of unmounting: write everything, free the driver data. */
    void (*unmount)(struct filesystem *fs);
};

struct filesystem {
    const struct fs_ops *ops;
    void                *data;          /* the driver's own state           */
    const char          *type;          /* "fat32", "ramfs", "bootfs"       */
    struct block_device *device;        /* NULL for RAM filesystems         */
    bool                 read_only;
    /* The driver's open makes FILE_UNNAMED files (K246): only the RAM
     * file system where names of open files may go (/dev/shm). Any other
     * driver would take the flag for a plain open of the folder, so the
     * VFS refuses it (-EINVAL) unless this is set. */
    bool                 unnamed_files;
    bool                 ignore_case;   /* names match whatever their ASCII
                                           case ("README" is "readme"): FAT,
                                           exFAT, NTFS. The VFS's own name
                                           checks follow it (bind roots)   */
    /* Every entry answers to its own name alone, up to ASCII case (which
     * the agents' private-folder rule folds anyway): ext4 (a casefold
     * folder folds ASCII only), ramfs, devfs, bootfs. Set by the driver
     * after vfs_filesystem_init. False, the default, means the VFS can't
     * assume it - FAT's 8.3 aliases, NTFS's DOS names, exFAT's upcase
     * table from the disk - and vfs_private_alias_locked compares what a
     * name reaches (audit 17 review M-2, K1702). A driver that forgets
     * pays for the check; it never skips it. One name within a folder:
     * a file's hard links in other folders (ext4, ramfs) are other
     * entries - vfs_link refuses one out of a private folder (K1706). */
    bool                 one_name;
    /* Changes to the names on it made through the VFS (every driver call
     * that makes, removes or moves a name: vfs.c's touched()); with
     * `serial`, what the agents' private-name cache is valid for
     * (vfs_private_alias_locked, K1702). fs->lock */
    uint64_t             names;
    uint32_t             volume_serial; /* the boot sector's serial number
                                           (FAT, exFAT, NTFS); 0 = none.
                                           Tells volumes on the same slot
                                           apart (security/policy.c)      */
    struct mutex         lock;          /* serialises every operation       */
    uint32_t             open_files;    /* protected by lock                */
    uint32_t             users;         /* operations in flight + open files;
                                           protected by the VFS mount lock  */
    uint32_t             sync_users;    /* of `users`, those held only by
                                         * vfs_sync_all (mount_lock)      */
    uint64_t             serial;        /* new at every vfs_mount and every
                                         * vfs_with_filesystem (a check or
                                         * repair: writes that bypass the
                                         * driver's change counts); never
                                         * 0 once mounted. fs->lock      */
    /* PRIVATE FOLDERS: a folder ("Kovalen/Home", relative to the root;
     * NULL: none) whose entries are each seen only by their owner and
     * root - for anyone else, an entry there and everything in it is not
     * there at all ("no such file"), and is left out of the listing. The
     * VFS enforces it for any file system with real owners (ext4: the
     * homes on the encrypted volume, session/homes.c); FAT and the RAM
     * file system do the same in their drivers. Set before anyone else
     * can reach the file system. */
    const char          *private_dir;
};

struct vfs_file {
    struct kobject     object;          /* KOBJECT_FILE                      */
    struct filesystem *fs;
    void              *node;            /* the driver's data for this file   */
    uint32_t           type;            /* FILE_TYPE_FILE / FILE_TYPE_DIR    */
    unsigned           flags;           /* FILE_READ / FILE_WRITE / ...      */
    struct mutex       lock;            /* protects position                 */
    uint64_t           position;        /* files: byte offset; dirs: cookie  */
    bool               write_access;    /* counted in the write-access table
                                         * (vfs_deny_write): this open writes */
    char              *path;            /* the absolute path it was opened at,
                                         * links resolved (vfs_realpath): what
                                         * the execution policy judges, and
                                         * for directories, what vfs_readdir
                                         * needs to show a mount point as
                                         * what is mounted there            */
    uint64_t           file_id;         /* which file this is, for a driver
                                         * whose opens of one file get
                                         * different nodes (NTFS: its record
                                         * number + 1); 0 = `node` says it.
                                         * See vfs_file_identity (fs/lock.h) */
    bool               secret_reads;    /* what a read gives is secret (the
                                         * random devices, K649): the system
                                         * call clears its buffers after the
                                         * copy, and stops a long read at a
                                         * signal or a kill               */
    bool               private_listing; /* a listing of fs->private_dir:
                                         * others' entries are skipped    */
    uint32_t           locks;           /* file locks this open holds
                                         * (fs/lock.c, under its lock)       */
};

/* Set up the root, /bin, /res, /tmp. Needs the heap and boot modules. */
void vfs_init(void);

/* Make an absolute path canonical. Returns 0, -EINVAL (not absolute) or
 * -ENAMETOOLONG. `out` must hold FILE_PATH_MAX bytes. */
int  vfs_normalize(const char *path, char *out);

/* Make `path` absolute and canonical: a relative path ("notes.txt",
 * "../a") is taken from directory `cwd` (itself absolute). `out` must hold
 * FILE_PATH_MAX bytes. 0, -EINVAL or -ENAMETOOLONG. */
int  vfs_join(const char *cwd, const char *path, char *out);

/* Attach `fs` at `path` (an existing, empty directory) / detach it.
 * The VFS takes ownership of fs (allocated by the driver) when mounted. */
int  vfs_mount(const char *path, struct filesystem *fs);
/* -EBUSY while it is in use: open files, a bind or mount inside it, or
 * a mapped file's changes that could not be written and are kept
 * (K372, mm/page_cache.h; the log says so). */
int  vfs_unmount(const char *path);
/* What forces such an unmount: the kept changes of the volume mounted
 * exactly at `path` are LOST, each logged with its file, its size and
 * `reason` (NULL: "by force"); then vfs_unmount can succeed. For a volume
 * that goes whatever happens (its disk unplugged; power-off does the same
 * in vfs_unmount_all). Returns how many files' changes went. */
size_t vfs_discard_kept_changes(const char *path, const char *reason);
/* Show the existing directory `target` (on a mounted filesystem) also at
 * the existing directory `path`: a bind mount. vfs_unmount(path) removes
 * it again; the filesystem can't be unmounted while it is bound. */
int  vfs_bind(const char *path, const char *target);
/* The n-th bind mount: where, and the folder it shows. */
bool vfs_bind_at_index(size_t n, char *path_out, char *target_out);
/* Which filesystem is mounted exactly at `path` (NULL if none). */
struct filesystem *vfs_mounted_at(const char *path);
/* For listings: the n-th mount (0, 1, ...); false when there are no more. */
/* The n-th filesystem mount (bind mounts not included). */
bool vfs_mount_at_index(size_t n, char *path_out, struct filesystem **fs_out);

/* Files. vfs_open returns a new reference (drop it with vfs_close). */
/* With FILE_NOFOLLOW, a link as the last part of `path` is -ELOOP. */
int  vfs_open(const char *path, unsigned flags, struct vfs_file **out);
void vfs_close(struct vfs_file *file);
/*
 * CONFINED LOOKUPS (vfs.c, "confined lookups"; kernel-internal, no system
 * call yet - G8, docs/AI.md section 6.2). `path` is relative to the open
 * directory `base` and must stay beneath it: an absolute path, a ".."
 * above the base, an absolute link or a link leading out of the base, and
 * crossing a mount point are all -EXDEV (Linux's openat2 RESOLVE_BENEATH
 * | RESOLVE_NO_XDEV). Links inside are followed as vfs_open does (not the
 * last part with FILE_NOFOLLOW). The usual permission checks apply. The
 * base renamed or replaced since it was opened: -ESTALE. "" is -ENOENT
 * ("." names the base). vfs_stat_beneath: `follow` as vfs_stat (true)
 * or vfs_lstat (false).
 */
int  vfs_open_beneath(struct vfs_file *base, const char *path, unsigned flags,
                      struct vfs_file **out);
int  vfs_stat_beneath(struct vfs_file *base, const char *path, bool follow,
                      struct file_info *out);
/* The same with every time to the nanosecond (struct file_details, as
 * FILE_TIMES_STAT gives them): what a copy compares a file by. */
int  vfs_details_beneath(struct vfs_file *base, const char *path, bool follow,
                         struct file_details *out);
/*
 * PLACES, for an agent's folder grants (security/agents.c): where a path
 * really is - the file system and the path inside it, links followed,
 * bind mounts seen through - with that file system's mount serial (a new
 * one after every mount, so a grant can tell "the same folder" from
 * "another disk mounted there since"). vfs_place: `path` must be a folder
 * the caller may reach (x on the folders above it); its resolved absolute
 * path goes to real_out, the path inside the file system to relative_out
 * (both FILE_PATH_MAX). 0, -ENOTDIR, -ENOENT, -EACCES. vfs_file_place:
 * the same for an open file (its path inside its file system now);
 * -ESTALE if another file system is mounted over it since.
 */
int  vfs_place(const char *path, char *real_out, struct filesystem **fs_out,
               uint64_t *serial_out, char *relative_out, bool *ignore_case_out);
int  vfs_file_place(struct vfs_file *file, char *relative_out, uint64_t *serial_out);
/* vfs_file_place, and in the same hold of the volume's lock whether that
 * path reaches a private folder by another name (vfs_private_alias_locked
 * into *alias_out): for the agents' handle checks (security/agents.c,
 * file_check_now and the revocation's closing; audit 17 review M1,
 * K1691). It calls the driver: no spinlock may be held. */
int  vfs_file_place_private(struct vfs_file *file, char *relative_out, uint64_t *serial_out,
                            int *alias_out);
/* Lock of fs held (security/agents.c, agent_file_check). Does `relative`
 * pass through one of the agents' private folders (security/
 * agent_private.h) by ANOTHER name than its own - FAT's 8.3 alias
 * "SEARCH~1" of ".search", an NTFS DOS name, whatever a driver answers
 * to? 1 yes, 0 no, or an error (it couldn't tell: refuse). 0 at once on
 * a file system whose names are one per entry (fs->one_name). */
int  vfs_private_alias_locked(struct filesystem *fs, const char *relative);

/* A file or link (vfs_unlink_beneath) or an empty folder
 * (vfs_rmdir_beneath) below `base` removed, as vfs_unlink and vfs_rmdir
 * do, the place decided as for vfs_open_beneath and the last part never
 * followed (a link goes itself). The base itself: -EBUSY. */
int  vfs_unlink_beneath(struct vfs_file *base, const char *path);
/* K820: vfs_unlink_beneath of a file that must still be the one `expect`
 * describes (size, modified time to the nanosecond), judged under the
 * volume's lock with the removal: else -ESTALE (also when gone), -ELOOP
 * for a link, -EISDIR for a folder, and nothing changes. */
int  vfs_unlink_beneath_known(struct vfs_file *base, const char *path,
                              const struct file_replace_expect *expect);
/* K1453: remove `path` only if it is still a symbolic link (never
 * followed) whose target is expect->size bytes long, judged under the
 * volume's lock with the removal (the other fields are not compared, but
 * reserved must be 0 and the nanoseconds in range: -EINVAL); -ESTALE for
 * anything else or gone, and nothing changes. */
int  vfs_unlink_beneath_link(struct vfs_file *base, const char *path,
                             const struct file_replace_expect *expect);
int  vfs_rmdir_beneath(struct vfs_file *base, const char *path);
/* A folder made below `base` (K3), as vfs_mkdir_flags does (the last
 * part is never followed: a link there is -EEXIST). */
int  vfs_mkdir_beneath(struct vfs_file *base, const char *path, unsigned flags);
/* A rename (replace false) or vfs_replace_ex (replace true) with both
 * names below `base`, the places decided as for vfs_open_beneath and
 * neither last part followed: for a replace, a link as `to` is -ELOOP
 * (FILE_REPLACE_NOFOLLOW); `expect` (replace only) as FILE_REPLACE_EXPECT.
 * Each name is checked again under the volume's lock with the change.
 * The base itself, on either side: -EBUSY (K3, docs/TRANSFERS.md). */
/* K3's links and modes (the transfer engine copies a link as a link and
 * a file's permissions): make a link `path` -> `target`, read the target
 * of the link `path` (into FILE_PATH_MAX bytes; the length, as
 * vfs_readlink), set the mode of `path` - each below `base`, its last
 * part never followed (chmod on a link: -ELOOP). The checks are
 * vfs_symlink's, vfs_readlink's and vfs_chmod's. */
int  vfs_symlink_beneath(struct vfs_file *base, const char *path, const char *target);
int  vfs_readlink_beneath(struct vfs_file *base, const char *path, char *out);
int  vfs_chmod_beneath(struct vfs_file *base, const char *path, uint32_t mode);
/* SYS_CHOWN beneath `base` (root only), a link at the end refused (-ELOOP). */
int  vfs_chown_beneath(struct vfs_file *base, const char *path, uint32_t uid, uint32_t gid);
/* FILE_BENEATH_RIGHTS (abi/file.h; fresh review of audit 14, F1): the
 * owner (root only) and mode (as vfs_chmod) of `path` below `base`, set
 * under the volume's lock only if `path` is the very file `held` is an
 * open of (else -ESTALE; a link: -ELOOP); FILE_RIGHTS_KEEP leaves a part.
 * vfs_file_set_rights does the same by the name `file` was opened at:
 * the kernel's own savers settle their temporaries with it while they
 * are still open. A part the volume keeps nothing of is left out; -ENOSYS
 * only when nothing asked for could be set. */
int  vfs_rights_beneath(struct vfs_file *base, const char *path, const struct vfs_file *held,
                        uint32_t mode, uint32_t uid, uint32_t gid);
int  vfs_file_set_rights(struct vfs_file *file, uint32_t mode, uint32_t uid, uint32_t gid);
int  vfs_rename_beneath(struct vfs_file *base, const char *from, const char *to,
                        bool replace, const struct file_replace_expect *expect);
/* K820: a rename (never a replace) whose `from` must still be the file
 * `from_expect` describes, judged as vfs_unlink_beneath_known does. */
int  vfs_rename_beneath_known(struct vfs_file *base, const char *from, const char *to,
                              const struct file_replace_expect *from_expect);
/* For the tests: `fn(arg)` runs inside every confined lookup between its
 * walk and its operation, with no lock held (NULL: none) - to race it. */
void vfs_beneath_set_test_hook(void (*fn)(void *arg), void *arg);
/* Off again, for the test runner (src/test/ktest_knobs.c); true if it was on. */
bool vfs_beneath_test_hook_disarm(void);

/*
 * A running program's file can't be written (debt K90): its pages are
 * mapped from the file's page cache, so a write would change the code of
 * a program already checked and running. vfs_deny_write marks `file`'s
 * file as such - -ETXTBSY if it is open for writing now - and while it is
 * marked, opening it for writing fails with -ETXTBSY (root included).
 * Every deny is undone by one vfs_allow_write. Read-only file systems
 * need nothing (0). -ENOMEM only if memory for its entry runs out: there
 * is no shared table to fill (K1004).
 */
int  vfs_deny_write(struct vfs_file *file);
void vfs_allow_write(struct vfs_file *file);
/* Files open for writing or running, machine-wide (for the tests). */
uint64_t vfs_write_access_entries(void);
long vfs_read(struct vfs_file *file, void *buffer, size_t size);
long vfs_write(struct vfs_file *file, const void *buffer, size_t size);
/* At an explicit offset, without moving the position. */
long vfs_pread(struct vfs_file *file, uint64_t offset, void *buffer, size_t size);
long vfs_pwrite(struct vfs_file *file, uint64_t offset, const void *buffer, size_t size);
/* For the page cache (mm/page_cache.c): straight to the file system,
 * never through the cache, at an offset (ignoring FILE_APPEND). The write
 * needs a file opened for writing on a writable file system (-EBADF,
 * -EROFS): the file system's own checks apply as for any write. */
long vfs_pread_direct(struct vfs_file *file, uint64_t offset, void *buffer, size_t size);
long vfs_pwrite_direct(struct vfs_file *file, uint64_t offset, const void *buffer, size_t size);
/* For the page cache: the cache's own open of the file `file` is an open
 * of - read-only, or with `write` for writing (counted as a writer, as
 * vfs_take_write_access; -EROFS on a read-only file system) - by the
 * kernel (no permission checks), at the path `file` was opened at, and
 * that path inside the file system (a new kmalloc'd string; relative_out
 * may be NULL). -ESTALE if that path now names another file (one renamed
 * or deleted while open, where the driver allows it). */
int  vfs_open_for_cache(struct vfs_file *file, bool write, struct vfs_file **out,
                        char **relative_out);
/* How many reads went to a file system driver (not served by a page
 * cache) since boot - for the tests (debt K91). */
uint64_t vfs_file_system_reads(void);
/* The new position, or -ESPIPE (a folder: only back to the start),
 * -EINVAL (an unknown whence; a result below 0 or beyond INT64_MAX; or
 * one counted from a size or position beyond INT64_MAX - which a damaged
 * or hostile volume's file can claim to have), or the driver's fstat
 * error (SEEK_END). */
int64_t vfs_seek(struct vfs_file *file, int64_t offset, int whence);
int  vfs_truncate(struct vfs_file *file, uint64_t size);
int  vfs_readdir(struct vfs_file *file, struct file_entry *out);    /* 1, 0, error */
/* Does `dir`'s listing keep its place when names it gave are removed
 * (fs_ops.listing_keeps_place)? */
bool vfs_listing_keeps_place(const struct vfs_file *dir);
int  vfs_fstat(struct vfs_file *file, struct file_info *out);
/* SYS_FILE_SYNC, fsync: what the open `file` changed (its mapped pages
 * too) on the disk before it returns - its data and what describes it
 * (struct fs_ops' fsync). A folder: its entries. 0, or -EIO when it did
 * not all reach the disk. A read-only file system: 0. */
int  vfs_file_sync(struct vfs_file *file);

/*
 * CHANGE STAMPS: which file an open is, and how often it has changed, as
 * far as the file system can tell - for a verdict about a file's bytes
 * that may be kept while the file stays the same (security/apps.c).
 *   serial    the file system's mount (struct filesystem's serial):
 *             another after an unmount and a mount again, or a check
 *   identity  the file, never reused while mounted (ext4: the inode
 *             number and its generation; the RAM file system: a number
 *             given once)
 *   changes   grows at every change of the file through its driver: its
 *             bytes, its size, its owner, mode or link count, and for a
 *             folder its entries (a name added, removed or renamed)
 * Two equal stamps of one file system's file mean nothing changed in
 * between - except through an open that still writes: a shared mapping
 * changes the page cache before the file (vfs_file_has_writers says if
 * there is one). -ENOSYS where the driver keeps no counts (FAT, exFAT,
 * NTFS: their entries have no room for one), -EIO for an ext4 volume that
 * failed a write.
 */
struct vfs_stamp {
    uint64_t serial;
    uint64_t identity;
    uint64_t changes;
};
int  vfs_file_stamp(struct vfs_file *file, struct vfs_stamp *out);
/* Is the file of this open open for writing now (by anyone)? */
bool vfs_file_has_writers(struct vfs_file *file);

/* Names. */
int  vfs_stat(const char *path, struct file_info *out);
/* Like vfs_stat, but a symbolic link is described itself (FILE_TYPE_LINK),
 * not followed. */
int  vfs_lstat(const char *path, struct file_info *out);
/* Links (abi/file.h, LINKS). vfs_symlink makes a link at `path` holding
 * `target` (any text of 1 to FILE_PATH_MAX - 1 bytes: -EINVAL otherwise).
 * vfs_readlink copies the target of the link at `path` into `out`
 * (FILE_PATH_MAX bytes) and returns its length. vfs_link gives the file
 * at `existing` (followed if a link) the second name `path`. All need w on
 * the folder the new name goes in, like creating a file; -EPERM where the
 * file system has no links. */
int  vfs_symlink(const char *target, const char *path);
int  vfs_readlink(const char *path, char *out);
int  vfs_link(const char *existing, const char *path);
/* The absolute path `path` really names: normalised, every symbolic link
 * in it replaced by its target (the last part too if `follow_last`). The
 * parts need not exist (resolving stops at the first one that doesn't).
 * `out` must hold FILE_PATH_MAX bytes. 0, -ELOOP, -EACCES (a link the
 * caller may not follow), -EINVAL, -ENAMETOOLONG. */
int  vfs_realpath(const char *path, bool follow_last, char *out);
/* vfs_stat with the checks made for `cred` instead of the calling thread
 * (search on the way, private folders, an agent's grants). */
int  vfs_stat_as(const struct cred *cred, const char *path, struct file_info *out);
/* May `cred` work in folder `path` (absolute)? The checks SYS_CHDIR makes
 * (K1217): the path resolved (links replaced, as `pwd -P`: into `out`,
 * FILE_PATH_MAX bytes), every folder on the way searchable for `cred`, no
 * private folder or agent's limit in the way - on the path as given and
 * the resolved one - and the last part a folder it may enter (x). 0,
 * -ENOENT, -ENOTDIR, -EACCES, -ELOOP, ... */
int  vfs_work_folder(const struct cred *cred, const char *path, char *out);
int  vfs_mkdir(const char *path);
/* vfs_mkdir with `flags` 0 or FILE_PRIVATE: made 0700 under the volume's
 * lock, before anyone can open it (K1459; a volume without modes makes
 * it as always). Other bits: -EINVAL. */
int  vfs_mkdir_flags(const char *path, unsigned flags);
int  vfs_unlink(const char *path);
int  vfs_rmdir(const char *path);
int  vfs_rename(const char *from, const char *to);
/* SYS_FILE_REPLACE: the file `from` replaces the file `to` atomically,
 * even across a power cut (struct fs_ops' replace; docs/SAFE_SAVING.md):
 * once it returns, `to` names the new file on the disk. `to` not there:
 * a plain rename. Files only (-EISDIR for a folder on either side), on
 * one volume (-EXDEV). A link as `to` is followed: the file it names is
 * replaced. Permissions: those of renaming `from`, and of deleting `to`.
 * -ENOSYS where the file system has no replace. */
int  vfs_replace(const char *from, const char *to);
/* The same with SYS_FILE_REPLACE's flags (FILE_REPLACE_*, abi/syscall.h):
 * NOFOLLOW refuses a link as `to` (-ELOOP); EXPECT replaces only while
 * `to` is the file `expect` describes (-ESTALE). flags 0 is vfs_replace. */
int  vfs_replace_ex(const char *from, const char *to, uint32_t flags,
                    const struct file_replace_expect *expect);
/* A saver's whole job, for the kernel's own files (the time zone, the
 * firewall's rules): `size` bytes of `data` into a new file next to
 * `path` (path + ".new"), synced (vfs_file_sync), then vfs_replace over
 * `path`, which gets `mode` (0: the file system's default). After a
 * power cut at any point, `path` holds the whole old file or the whole
 * new one. A leftover path + ".new" from an earlier cut is overwritten.
 * `size` 0 saves an empty file (data may then be NULL). -EINVAL: path
 * NULL, empty or not absolute, data NULL with a size, mode bits beyond
 * FILE_MODE_BITS; -ENAMETOOLONG: path + ".new" does not fit in
 * FILE_PATH_MAX; -EISDIR: path is a folder (nothing is made). A failure
 * after path + ".new" was made deletes it again where the volume still
 * takes writes, and never touches `path`. */
int  vfs_save_atomic(const char *path, const void *data, size_t size, uint32_t mode);
/* (vfs_save_atomic never follows a link at path + ".new": -ELOOP, review
 * r3 finding 9. Its fixed name is the kernel's own folders' protocol.)
 *
 * SAVING IN ANYONE'S FOLDER (review r3, findings 7-9; fs/vfs.c): a new
 * file beside `path`, `path`'s folder + "/.TAG-TICKS-N", made exclusive
 * (never a link followed, never an existing file reused: another name is
 * tried on -EEXIST) and private (0600 from the create on: FILE_PRIVATE),
 * opened for writing into *out; its name into `temp_out` (FILE_PATH_MAX).
 * Then vfs_temp_settle once the data is synced: the owner (`set_owner`:
 * `uid`/`gid`) and `mode` set - only now, on the still-open `file`
 * (vfs_file_set_rights: never on another file put at the temporary's
 * name meanwhile, fresh review of audit 14, F1) - then `file` closed
 * (always: vfs_temp_settle takes it over) and vfs_replace over `path`.
 * Any failure but -ENOSYS (FAT and exFAT keep no owner or mode per file:
 * the place decides) deletes the temporary and leaves `path` as it was. vfs_save_whole does both for
 * `size` bytes of `data`, with the mode and owner of `like` (the file it
 * replaces, as vfs_lstat gave it), or VFS_NEW_FILE_MODE and the caller's
 * own for a new file (`like` NULL). -EINVAL, -ENAMETOOLONG, -EISDIR as
 * vfs_save_atomic. */
#define VFS_NEW_FILE_MODE 0644u
int  vfs_temp_beside(const char *path, const char *tag, char *temp_out, struct vfs_file **out);
int  vfs_temp_settle(struct vfs_file *file, const char *temp, const char *path, uint32_t mode,
                     bool set_owner, uint32_t uid, uint32_t gid);
int  vfs_save_whole(const char *path, const void *data, size_t size,
                    const struct file_info *like);
/* Change a file's mode (the owner or root: else -EPERM) / owner and group
 * (root only: -EPERM; an unknown account: -EINVAL). A filesystem that
 * can't store them: -ENOSYS. FAT32 keeps only "read-only" (fat.c). */
int  vfs_chmod(const char *path, uint32_t mode);
/* A file's times (SYS_FILE_TIMES, abi/file.h FILE TIMES): by path
 * (`follow`: a link as the last part is followed) or by open file. SET
 * checks the caller (the owner or root; "now" also whoever may write)
 * and the values, refuses the security store (its guard) and read-only
 * volumes. */
int  vfs_get_times(const char *path, bool follow, struct file_times *out);
int  vfs_fget_times(struct vfs_file *file, struct file_times *out);
/* stat (or lstat: !follow) / fstat and the times together, in one walk
 * of the path (FILE_TIMES_STAT, FILE_TIMES_FSTAT: musl's stat). */
int  vfs_stat_details(const char *path, bool follow, struct file_details *out);
int  vfs_fstat_details(struct vfs_file *file, struct file_details *out);
int  vfs_set_times(const char *path, bool follow, const struct file_times *in);
int  vfs_fset_times(struct vfs_file *file, const struct file_times *in);
int  vfs_chown(const char *path, uint32_t uid, uint32_t gid);
/* The volume `path` is on: its size and free space. For an agent only
 * through a place its folder grants cover (K430: -EACCES otherwise, and
 * a record), as for its files. */
int  vfs_statfs(const char *path, struct fs_info *out);
/* The serial number of the volume `path` is on (struct filesystem's
 * volume_serial; 0 = none). 0 or the errors of finding it. */
int  vfs_volume_serial(const char *path, uint32_t *out);
/* The plug number of the device the volume `path` is on (struct
 * block_device's plug: new at every block_register, so another stick
 * under the same name has another); 0 for a volume in memory. 0 or the
 * errors of finding it. */
int  vfs_volume_plug(const char *path, uint64_t *out);
/* Write all cached data of every filesystem to its disk. */
int  vfs_sync_all(void);
/* The same for the background flusher (block_set_sync_hook): the
 * filesystems on a disk that is away for a moment (block_waiting, K710)
 * are passed by - their changes stay cached for when it is back - so
 * they do not hold up the others. */
int  vfs_sync_background(void);
/* Write the cached data of the one filesystem `path` is on: 0, or -EIO
 * when it did not all reach the disk (or a disk lost writes earlier -
 * block_sync), or the errors of finding it. What a saver that must know
 * its data is safe calls. */
int  vfs_sync_path(const char *path);
/* Unmount everything (shutdown). Returns how many writable volumes stay
 * mounted because they are in use (read-only ones in use are normal). */
int  vfs_unmount_all(void);
/* The same, but the volume mounted at `keep` stays mounted (and is not
 * counted): the shutdown keeps the kernel log's volume to the last, so
 * what the unmount found reaches the kept log (audit 13). */
int  vfs_unmount_all_but(const char *keep);

/* Run fn(fs, arg) on the filesystem mounted exactly at `mount_path`, with
 * its lock held and counted as a user (so it can't be unmounted meanwhile).
 * Returns fn's result, or -EINVAL if nothing is mounted there. */
int  vfs_with_filesystem(const char *mount_path, int (*fn)(struct filesystem *fs, void *arg),
                         void *arg);

/*
 * Read a whole file into a new kmalloc'd buffer (at least 1 byte, even for
 * an empty file): 0 and *data_out, *size_out; -EFBIG if the file is
 * larger than max_size when opened; -EISDIR for a folder; -EINVAL for a
 * NULL argument; or the errors of opening and reading it. The file's size
 * is taken once, when it is opened, and that is what is read - also if it
 * changes meanwhile: a file that SHRINKS gives what was still there
 * (*size_out = the bytes actually read, fewer than its size was), one that
 * GROWS gives only its first `size` bytes, so the buffer never holds more
 * than max_size, whatever another writer does. A reader that must have
 * one consistent version takes a file lock (fs/lock.h) or reads a file
 * saved with vfs_save_atomic, which never changes in place.
 */
int  vfs_read_whole(const char *path, size_t max_size, void **data_out, size_t *size_out);
/* For the tests: `hook` (NULL: none) runs inside vfs_read_whole between
 * taking the size and reading, to change the file at exactly that moment. */
void vfs_set_read_whole_hook_for_tests(void (*hook)(struct vfs_file *file));

/* For filesystem drivers: set up a struct filesystem. */
void vfs_filesystem_init(struct filesystem *fs, const struct fs_ops *ops,
                         const char *type, void *data);

struct vfs_file *vfs_file_from_object(struct kobject *object);

/* The RAM filesystem (ramfs.c): its root directory belongs to uid/gid
 * with `mode` (e.g. 01777 for /tmp). And the boot programs (bootfs.c). */
struct filesystem *ramfs_create(uint32_t uid, uint32_t gid, uint32_t mode);
/* /dev: null, zero and the folder shm (devfs.c). */
struct filesystem *devfs_create(void);
/* Its top folder's entries are seen only by their owners and root (the
 * folders in /home, when there is no disk to keep them on). */
void ramfs_make_private(struct filesystem *fs);
/* Open files' names may be removed and renamed (Unix's rule; elsewhere
 * an open file is busy): the file lives on until its last open is gone.
 * For /dev/shm, where "open, unlink, map" is how shared memory is made
 * private (memfd_create, shm_open + shm_unlink). */
void ramfs_unlink_open(struct filesystem *fs);
/* For the tests: the work a ramfs has done so far - entries its readdir
 * stepped over, names its lookups compared (K143: both stay linear). */
void ramfs_steps(struct filesystem *fs, uint64_t *readdir_steps, uint64_t *lookup_steps);
/*
 * A ramfs's own limits (ramfs.c, LIMITS), on top of the RAM reserve that
 * every ramfs keeps. Reaching one is -ENOSPC. max_pages 0: no limit of
 * its own (RAM only). The defaults: no page limit, 2^20 inodes, 2^20
 * names per folder - also the largest values allowed (-EINVAL above them,
 * or for 0). A limit set below what is used now refuses new things only.
 */
struct ramfs_limits {
    uint64_t max_pages;             /* data pages of all its files      */
    uint64_t max_inodes;            /* files, folders and links         */
    uint32_t max_entries;           /* names in one folder              */
    /* Per account (K1012; 0: none): what one account other than root may
     * hold here - data pages, inodes. Counted for what is made while they
     * are set; at most RAMFS_ACCOUNT_SLOTS accounts hold things at once. */
    uint64_t account_pages;
    uint32_t account_inodes;
};
#define RAMFS_ACCOUNT_SLOTS 4096
/* RAM a ramfs never takes: whatever its limits, a file system in RAM
 * leaves the last 4 MiB to the kernel (a test that starves the RAM on
 * purpose and still needs to create a file leaves at least this). */
#define RAMFS_RESERVE_PAGES 1024
int  ramfs_set_limits(struct filesystem *fs, const struct ramfs_limits *limits);
/* What a ramfs holds now: data pages, inodes (counting nameless open ones). */
void ramfs_usage(struct filesystem *fs, uint64_t *pages, uint64_t *inodes);
/* For the tests (fault injection): after `after` more allocations of its
 * own (a name, an inode, a link's text, a page array, a data page), each
 * further one fails as if RAM were full; -1 turns it off again. */
void ramfs_fail_allocations(struct filesystem *fs, int64_t after);
/* A bootfs showing the boot modules of one folder (BOOT_FOLDER_PROGRAMS or
 * BOOT_FOLDER_RESOURCES, proc/programs.h). */
struct filesystem *bootfs_create(const char *folder);

#endif
