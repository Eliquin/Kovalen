/*
 * exfat.h - exFAT volumes (USB drives, SD cards, external disks): read,
 * and written where writing is allowed. See exfat.c.
 *
 * Writing follows the same rule as FAT32: only on a device that is not
 * read-only (a USB disk needs the boot option usbdisk=rw, an NVMe SSD
 * nvme=rw). On top of that a volume stays read-only - with the reason in
 * the kernel log - when it uses something this driver doesn't write
 * (TexFAT, unknown flags or entries), when its boot region checksum, its
 * bitmap or its upcase table is wrong, or when it was not unmounted
 * cleanly. Files can be bigger than 4 GiB (sizes are 64-bit).
 *
 * exfat_fsck/exfat_fsck_device check a volume (the shell's fsck), and
 * exfat_fsck_device can repair an unmounted one on a writable device:
 * lost clusters, PercentInUse, cut chains, checksums and the dirty flag.
 */
#ifndef FS_EXFAT_H
#define FS_EXFAT_H

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>

struct block_device;
struct filesystem;

/* Does the device hold an exFAT volume? (boot sector check only) */
bool exfat_probe(struct block_device *dev);

/* Mount it: *out is ready for vfs_mount(). Read-only unless the device
 * and the volume both allow writing (fs->read_only says which). Nothing is
 * written until the first change. */
int exfat_mount(struct block_device *dev, struct filesystem **out);

/* Expand the compressed upcase table (`units` 16-bit values) into a full
 * 65536-entry table. For the tests. */
int exfat_expand_upcase(const uint16_t *in, size_t units, uint16_t *table);

/* What exfat_check found. A consistent volume has only zeros in the
 * problem counts. */
struct exfat_check_report {
    uint32_t directories;       /* including the root                     */
    uint32_t files;
    uint32_t free_clusters;     /* free in the bitmap                     */
    uint32_t bad_sets;          /* wrong checksum, name hash or sizes     */
    uint32_t bad_chains;        /* a chain shorter or longer than its size,
                                   or clusters outside the volume         */
    uint32_t cross_links;       /* a cluster used twice                   */
    uint32_t lost_clusters;     /* used in the bitmap, owned by nothing   */
    uint32_t used_but_free;     /* owned by a file, free in the bitmap    */
    bool     free_count_wrong;  /* the driver's free count disagrees      */
    bool     marked_dirty;      /* VolumeDirty is set on the disk         */
};

/* Check a mounted exFAT volume (its lock held: see vfs_with_filesystem):
 * every entry set, chain and bitmap bit. Only reads. -EINVAL if `fs` is
 * not exFAT. */
int exfat_check(struct filesystem *fs, struct exfat_check_report *out);

/*
 * `fsck` for exFAT: a fuller check than exfat_check that says what it
 * found in plain words (one line at a time through `say`, which may be
 * NULL), and a repair. What a problem count means:
 */
struct exfat_fsck_report {
    uint32_t directories, files;
    uint32_t used_clusters, free_clusters;  /* by what the files own        */
    uint32_t bad_checksums;     /* a set's checksum is wrong (the set is sane) */
    uint32_t bad_sizes;         /* ValidDataLength past DataLength          */
    uint32_t bad_chains;        /* a chain broken, shorter or longer than its size */
    uint32_t cross_links;       /* a file using clusters another already uses */
    uint32_t lost_clusters;     /* marked used, owned by nothing            */
    uint32_t used_but_free;     /* owned by a file, marked free             */
    uint32_t stray_entries;     /* in-use entries outside any set           */
    uint32_t duplicate_sets;    /* a set in its folder twice, byte for byte: a
                                 * replace cut off (K320); the repair drops
                                 * the second                                */
    uint32_t not_understood;    /* what the repair won't touch (any: no repair) */
    uint8_t  percent_on_disk;   /* the boot sector's PercentInUse (0xFF: unknown) */
    uint8_t  percent_real;
    bool     percent_wrong;     /* off by more than rounding                */
    bool     marked_dirty;      /* VolumeDirty set: not unmounted cleanly   */
    bool     media_failure;     /* the MediaFailure flag is set             */
    /* A repair: */
    uint32_t repaired;          /* fixes made                               */
    bool     dirty_cleared;     /* the volume is clean and marked clean now */
    char     refused[112];      /* why no repair was made ("": it was, or none needed) */
};
typedef void (*exfat_say_fn)(void *context, const char *line);

/* Every problem in the report (0: a consistent volume). */
uint32_t exfat_fsck_problems(const struct exfat_fsck_report *r);

/* Check a MOUNTED exFAT volume (its lock held: vfs_with_filesystem).
 * Only reads. -EINVAL if `fs` is not exFAT. */
int exfat_fsck(struct filesystem *fs, struct exfat_fsck_report *out, exfat_say_fn say,
               void *context);

/*
 * Check, and with `repair` repair, the exFAT volume on an UNMOUNTED device
 * (the caller keeps it so: unmounted, its disk claimed). A repair needs a
 * writable device (-EROFS) and a volume this driver fully understands
 * (one FAT, known flags, a right boot checksum, bitmap and upcase table;
 * no TexFAT, no media failure, no entry set that makes no sense): else
 * out->refused says why and nothing is written. It frees lost clusters,
 * marks used ones used, cuts a file that runs into another's clusters (or
 * whose chain breaks) to its good part - never deletes one - ends chains
 * that run past their size, writes wrong set checksums again when the set
 * is otherwise sane, drops the second of two identical sets in a folder
 * (a replace cut off, K320), then syncs, writes PercentInUse and clears
 * VolumeDirty last. A volume found clean after it mounts read-write again.
 */
int exfat_fsck_device(struct block_device *dev, bool repair, struct exfat_fsck_report *out,
                      exfat_say_fn say, void *context);
/*
 * The same, and a repair that can be stopped (the computer shutting
 * down): `stop(stop_context)` (NULL: never) is asked before the first
 * write, before each entry set and every 8192 clusters of the bitmap's
 * pass - only where every fix made so far is whole. True: the repair
 * stops there, writes what it fixed (out->repaired counts it), keeps
 * VolumeDirty set (the volume mounts read-only until a repair finishes)
 * and returns -ECANCELED; asked before anything was written, nothing is.
 */
int exfat_fsck_device_ex(struct block_device *dev, bool repair, struct exfat_fsck_report *out,
                         exfat_say_fn say, void *context, bool (*stop)(void *stop_context),
                         void *stop_context);

/*
 * Erase `dev` and make an empty exFAT volume on it (exfat_mkfs.c, with
 * the layout of exfat_format.c): the whole device, the cluster size
 * Windows picks, the recommended up-case table, `label` (NULL or "": none;
 * else up to 11 printable ASCII characters, none of " * / : < > ? \ |,
 * case kept). 0, -EROFS (a read-only device: nothing is written), -EBUSY
 * (in use, e.g. mounted), -EINVAL (the label), -ENOSPC (under 1 MiB),
 * -ENOMEM, or a write's error (then the device holds no volume: the old
 * boot region is cleared before anything else and the new one written
 * last). `progress` (fat.h) may be NULL; its `cancelled` isn't asked.
 */
struct fat_progress;
int exfat_format(struct block_device *dev, const char *label,
                 const struct fat_progress *progress);
/* Would exfat_format fit on `sectors`? 0 or -ENOSPC. */
int exfat_format_fits(uint64_t sectors);

/* For the tests (src/proc/safe_save_test.c). True: new entry sets go
 * wherever they fit, as other systems place them - also where a set's
 * file and stream entries lie in two sectors - so that a replace of such
 * a set (moved to a new place, struct fs_ops' replace) can be tried. */
extern bool exfat_test_place_anywhere;
/* How many replaces had to move the old set (its head in two sectors). */
extern uint64_t exfat_replace_moves;

#endif
