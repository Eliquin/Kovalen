/*
 * ktest_disk.h - disks for the kernel tests: exFAT volumes made by hand,
 * and power cuts.
 *
 * EXFAT. Kovalen doesn't format exFAT, so the tests make their volumes
 * themselves, on RAM disks: a boot region with its checksum, a FAT, the
 * allocation bitmap, an upcase table and a root directory - what
 * mkfs.exfat writes, small (fs/exfat_test.c, proc/safe_save_test.c).
 *
 * POWER CUTS. powercut_attach wraps a disk's driver so that its writes
 * can be made to stop, silently, after a budget of sectors - the power
 * going at that moment; the driver above can't tell (fs/ext4_write_test.c,
 * proc/safe_save_test.c). From powercut_mark on it also remembers what
 * every sector held before its first write, so powercut_rewind puts the
 * disk back as it was at the mark and the next cut starts from the same
 * place - without a copy of the whole disk. A write lands whole or not at
 * all (one request: a cache block, or a run of them). One disk at a time:
 * the tests run one by one.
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

/* Wrap `disk`'s driver: writes counted, none dropped yet. 0 or -ENOMEM. */
int  powercut_attach(struct block_device *disk);
/* The driver back as it was; the remembered sectors given back. */
void powercut_detach(struct block_device *disk);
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

#endif
