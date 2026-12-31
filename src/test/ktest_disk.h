/*
 * ktest_disk.h - disks for the kernel tests: exFAT volumes made by hand,
 * and power cuts.
 *
 * EXFAT. The tests make their volumes themselves, on RAM disks: a boot
 * region with its checksum, a FAT, the allocation bitmap, an upcase table
 * and a root directory - what mkfs.exfat writes, small, with a layout the
 * tests know (fs/exfat_test.c, proc/safe_save_test.c). It is kept apart
 * from Kovalen's own formatter (fs/exfat_format.c, K492) on purpose: a
 * mistake in that one can't hide in volumes made by itself.
 *
 * POWER CUTS. powercut_attach wraps a disk's driver so that its writes
 * can be made to stop, silently, after a budget of sectors - the power
 * going at that moment; the driver above can't tell (fs/ext4_write_test.c,
 * proc/safe_save_test.c). From powercut_mark on it also remembers what
 * every sector held before its first write, so powercut_rewind puts the
 * disk back as it was at the mark and the next cut starts from the same
 * place - without a copy of the whole disk. A write lands whole or not at
 * all (one request: a cache block, or a run of them). Each wrapped disk
 * has its own state (a disk a failed test left wrapped keeps its own and
 * never writes into another's, audit 13); the calls without a disk act
 * on the disk wrapped last, and do nothing (powercut_rewind: -ENODEV)
 * once it is unwrapped. Unwrap (powercut_detach) only an unregistered
 * disk: then nothing writes through the wrapper.
 */
#ifndef TEST_KTEST_DISK_H
#define TEST_KTEST_DISK_H

#include <stdint.h>
#include <stdbool.h>

struct block_device;

/* ------------------------------------------------------------- exFAT -- */

struct ktest_exfat_layout {
    uint32_t cluster_shift;             /* bytes */
    uint32_t fat_sector, fat_length, heap_sector, cluster_count;
    uint32_t bitmap_cluster, upcase_cluster, root_cluster;
};

/* Format `dev` (not registered yet: written through its driver) as exFAT
 * with clusters of 1 << cluster_shift bytes; `l` says where things are. */
int ktest_make_exfat(struct block_device *dev, uint32_t cluster_shift, const char *label,
                     struct ktest_exfat_layout *l);
/* The first sector of a cluster. */
uint64_t ktest_exfat_cluster_lba(const struct ktest_exfat_layout *l, uint32_t cluster);

/* -------------------------------------------------------- power cuts -- */

/* Wrap `disk`'s driver: writes counted, none dropped yet. 0, -ENOMEM, or
 * -EBUSY if it is wrapped already. It becomes the disk the calls below
 * act on. */
int  powercut_attach(struct block_device *disk);
/* Is `disk` wrapped? */
bool powercut_attached(const struct block_device *disk);
/* The driver back as it was; the remembered sectors given back. 0, or
 * -EBUSY (said in the log; nothing changed) if `disk` is still
 * registered: unregister it first. */
int  powercut_detach(struct block_device *disk);
/* From now on, the writes beyond `budget` sectors are dropped (UINT64_MAX:
 * none); the count starts again at 0. */
void powercut_arm(uint64_t budget);
/* Sectors written (that reached the disk) since the last powercut_arm. */
uint64_t powercut_written(void);
/* Whether a write was dropped since the last powercut_arm. */
bool powercut_dropped(void);
/* The disk as it is now is where powercut_rewind goes back to. */
void powercut_mark(void);
/* Put back every sector written since powercut_mark, through the driver:
 * the disk must not be registered then, so that no cache keeps the newer
 * data. 0 or the driver's error. */
int  powercut_rewind(void);

/* What a write past the budget does. */
enum powercut_mode {
    POWERCUT_DROP,                      /* "succeeds", reaches nothing      */
    POWERCUT_FAIL,                      /* -EIO                             */
};
/* From now on the first `writes` write requests reach the disk and every
 * later one is dropped or fails (`mode`); UINT64_MAX: none. The counts
 * start again at 0. */
void powercut_arm_writes(uint64_t writes, enum powercut_mode mode);
/* Write requests that reached the disk since the last arm. */
uint64_t powercut_requests(void);
/* The disk, out of the device list (block_unregister), as if unplugged
 * and plugged in again: what the block layer remembers of failed writes
 * (WHEN WRITES FAIL: read-only, lost and failed counts) is cleared, as a
 * new device starts. A RAM disk can't be plugged in again; this is the
 * same for the tests. */
void powercut_replug(struct block_device *disk);

/* ----------------------------------------------- volumes on a RAM disk -- */

enum ktest_fs { KTEST_FS_FAT32, KTEST_FS_EXFAT, KTEST_FS_EXT4 };

struct ktest_volume {
    enum ktest_fs kind;
    struct block_device *disk;
    const char *mount;                  /* where ktest_volume_mount puts it */
    bool mounted;
};

/* What the file system's own checker said about an unmounted volume. */
struct ktest_fsck {
    uint32_t problems;                  /* found by the first check          */
    uint32_t left;                      /* still there after the repair      */
    bool     repaired;                  /* a repair ran (problems > 0)       */
    uint32_t harmful;                   /* of the first check's problems, those
                                         * worse than lost space: an entry
                                         * naming free or shared clusters, a
                                         * size its chain doesn't hold, a
                                         * stray entry (audit 9, K1008)       */
    char     what[160];                 /* the problems, in words            */
};

const char *ktest_fs_name(enum ktest_fs kind);
/* A RAM disk of `sectors` named `name` with a fresh volume of `kind`,
 * registered (not mounted, "ejected": nothing mounts it on its own), its
 * writes through the power-cut wrapper (not armed). 0 or an error; on an
 * error nothing is left. */
int  ktest_volume_make(struct ktest_volume *v, enum ktest_fs kind, const char *name,
                       uint64_t sectors, const char *mount);
/* Unmounted, unregistered, the wrapper off, the RAM disk freed. */
void ktest_volume_drop(struct ktest_volume *v);
int  ktest_volume_mount(struct ktest_volume *v);
int  ktest_volume_unmount(struct ktest_volume *v);
/* After a cut: unmounted (its error ignored: the power is gone), out of
 * the device list (the cache's copies forgotten, kept failed writes lost),
 * plugged in again (powercut_replug), back in the list; the power on
 * (powercut_arm_writes(UINT64_MAX)). The disk holds what reached it. */
int  ktest_volume_reboot(struct ktest_volume *v);
/* ktest_volume_reboot, then the disk put back as it was at powercut_mark. */
int  ktest_volume_rewind(struct ktest_volume *v);
/* Check the unmounted volume with its own checker; with problems and
 * `repair`, repair it and check again. FAT: fat_check (repair: lost
 * clusters freed, chains cut, sizes and the free count corrected). exFAT:
 * exfat_fsck_device. ext4: mounted (the journal replayed: ext4's repair)
 * and ext4_check, which has no repair: `left` is `problems`. The volume
 * is unmounted again after. 0 or an error from the checker. */
int  ktest_volume_fsck(struct ktest_volume *v, bool repair, struct ktest_fsck *out);

#endif
