/*
 * block.h - block devices: disks, partitions, RAM disks.
 *
 * WHAT IS A BLOCK DEVICE?
 * A disk is not like memory: you can't read one byte from it. You read
 * and write whole SECTORS of 512 bytes, by number ("LBA" - logical block
 * address: sector 0, 1, 2, ...). Every kind of disk looks the same from
 * here: a SATA disk, a partition of it, a disk made of RAM. Filesystems
 * (FAT32) are written against this one interface and work on all of them.
 *
 *     filesystem (FAT32)
 *          |  block_read / block_write (any sector range)
 *     block cache  (block.c: recently used disk data, kept in RAM)
 *          |  ops->read / ops->write (whole 4 KiB blocks)
 *     driver  (ahci.c: SATA disks, ramdisk.c: disks made of RAM)
 *
 * PARTITIONS
 * A disk is usually divided into partitions (see partition.c). A partition
 * is a block device too: "sata0p1" is sectors start..start+size-1 of the
 * disk "sata0". It has no driver of its own; its reads become reads of the
 * whole disk, so both share one cache.
 *
 * THE CACHE (WRITE-BACK)
 * Disk access is slow compared to RAM, so recently used blocks stay in
 * memory. Writes only change the cached copy and mark it "dirty"; the
 * data goes to the disk later - every few seconds (the "flusher" thread),
 * when the cache needs space, or on block_sync() / shutdown. Many small
 * writes to the same place (like the FAT table) thus cost one disk write.
 * The price: data written in the last few seconds is lost if the power
 * fails. That's the same trade-off every desktop OS makes; `sync` and a
 * clean shutdown make it safe.
 *
 * WHEN WRITES FAIL (G5, the owner's choice: kept, retried only when asked)
 * A block the disk refuses three times in a row is not thrown away: it
 * stays in the cache, dirty and QUARANTINED ("failed") - still readable,
 * so what was written can still be read back and copied elsewhere. The
 * disk turns read-only ("writes failed; unwritten data is kept"), so no
 * new dirty data can pile up behind it: the quarantine can only hold what
 * was dirty when the disk failed, which bounds its memory. Writing back
 * (sync, the flusher, making room) skips failed blocks and never retries
 * them on its own; block_sync of the disk - and of an encrypted volume on
 * it, whose flush is a sync of the disk - returns -EIO while it has any.
 * Then a person decides (the Disks app, the shell's `disk retry` and
 * `disk discard`, both root's, through the disk manager's jobs):
 *   block_retry_failed    try each failed block once more (a cable put
 *                         back, a stick that cooled down); written ones
 *                         are clean again, and when none is left a disk
 *                         that was writable before is writable again;
 *   block_discard_failed  drop them, loudly: that data is lost (counted in
 *                         lost_writes; the disk stays read-only until it is
 *                         plugged in again or Kovalen restarts, as when the
 *                         cache gave up on its own before G5).
 * A disk that goes away (unplugged) with failed blocks loses them, loudly.
 * A USB disk in use that drops off its bus first waits to come back (its
 * driver holds its reads and writes meanwhile; K710, A DISK THAT COMES
 * BACK below): only one that is not back in time goes away.
 */
#ifndef BLOCK_BLOCK_H
#define BLOCK_BLOCK_H

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include "lib/list.h"
#include "sync/mutex.h"

#define SECTOR_SIZE         512
#define BLOCK_NAME_MAX      16
#define BLOCK_MODEL_MAX     48

struct block_device;

/* What a driver provides. Called with whole cache blocks (or the last,
 * shorter piece at the end of a disk), from thread context; may sleep. */
struct block_ops {
    int (*read)(struct block_device *dev, uint64_t lba, size_t count, void *buffer);
    int (*write)(struct block_device *dev, uint64_t lba, size_t count, const void *buffer);
    /* Make the device's own write cache permanent (may be NULL). */
    int (*flush)(struct block_device *dev);
    /* The power is about to go (may be NULL): tell the device, so it
     * parks and records a clean power-off. Never writes the media; the
     * device is unusable after. 0 when it confirmed. */
    int (*shutdown)(struct block_device *dev);
    /* The disk's memory may go now (may be NULL; K1174). A driver that
     * sets this lets block_unregister stop waiting for a reference that
     * isn't given back: past BLOCK_UNREGISTER_WAIT_MS it returns
     * BLOCK_UNREGISTER_LATER, the device off the list and its holders
     * named in the log, and a thread of the block layer calls this once,
     * after the last reference is given back and the disk's cached blocks
     * are dropped - from then on (and only then) the driver frees `dev`.
     * Called with no lock held; it must not call back into the block
     * layer for `dev`. Without it block_unregister waits for ever (saying
     * who holds the disk every BLOCK_HOLDERS_TELL_MS). */
    void (*release)(struct block_device *dev);
};

/* Who holds references to a whole disk (block.c, K1174): only for the
 * log line of a block_unregister that waits - a thread's name and how
 * many references it took and didn't give back yet. A reference given
 * back by another thread than the one that took it is taken off its
 * oldest holder, so the table can name the wrong thread then; the count
 * itself (refs) is always exact. */
#define BLOCK_HOLDERS 6
struct block_holder {
    const void *thread;                 /* identity only, never followed   */
    char        name[24];
    uint32_t    count;
};

/* What a disk is attached to (struct block_device.bus): shown by the
 * Disks app, which picks an icon by it. */
enum block_bus {
    BLOCK_BUS_OTHER,
    BLOCK_BUS_SATA,                     /* AHCI: SATA (and IDE-emulating) disks */
    BLOCK_BUS_NVME,
    BLOCK_BUS_USB,
    BLOCK_BUS_MEMORY,                   /* a RAM disk                       */
};

/* Who the hardware says a whole disk is (struct block_device.identity),
 * for the disk service's rules that bind to it (K1436; abi/volume.h
 * DISK_SVC_IDENTITY). Set by the driver BEFORE block_register and never
 * changed after, so it is read without a lock. A USB disk: its vendor and
 * product ids and its iSerialNumber string's UTF-16LE code units exactly
 * as it sent them. Anything else: usb false, serial_length 0 (no
 * identity: a rule that names one never matches it). */
#define BLOCK_IDENTITY_SERIAL_MAX 252
struct block_identity {
    bool     usb;
    uint16_t usb_vendor, usb_product;
    uint32_t serial_length;             /* bytes in serial (0: none)        */
    uint8_t  serial[BLOCK_IDENTITY_SERIAL_MAX];
};

struct block_device {
    char     name[BLOCK_NAME_MAX];      /* "sata0", "sata0p1", "ram0"      */
    char     model[BLOCK_MODEL_MAX];    /* for listings                     */
    uint64_t sectors;                   /* size in 512-byte sectors         */
    bool     read_only;
    /* Why it is read-only, for people ("started without nvme=rw"); set by
     * the driver, "" when writable (or when there is nothing to explain). */
    char     read_only_reason[48];
    uint8_t  bus;                       /* enum block_bus (whole disks)     */

    /* Whole disks: */
    const struct block_ops *ops;
    struct block_identity identity;     /* see above; partitions: their disk's */
    void    *driver_data;

    /* Partitions: */
    struct block_device *parent;        /* NULL for a whole disk            */
    uint64_t start;                     /* first sector on the parent       */
    int      partition_number;          /* 1, 2, ...                        */
    char     partition_type[24];        /* "FAT32", "EFI system", ...       */

    /* Bookkeeping (block.c). */
    struct list_node node;
    uint32_t users;                     /* mounted filesystems etc.         */
    uint32_t refs;                      /* references (block_get); a
                                         * partition's also count on its disk */
    bool     unregistered;              /* off the list; freed (partitions)
                                         * or handed back (disks) at refs 0 */
    bool     orphaned;                  /* whole disks: block_unregister
                                         * gave up waiting; ops->release
                                         * comes at refs 0 (K1174)          */
    struct block_holder holders[BLOCK_HOLDERS];
    uint32_t holders_other;             /* whole disks (devices_lock): the
                                         * references the table has no room
                                         * for (K1174)                      */
    bool     detached;                  /* whole disks: the hardware is gone
                                         * (a USB stick pulled out) - set
                                         * before it is unmounted, which may
                                         * wait for open files: its reads
                                         * fail meanwhile. For `recover` and
                                         * `image`, to tell a gone disk from
                                         * bad sectors.                    */
    /* Traffic at the driver level. Each is changed with an atomic add and
     * read with an atomic load (block_io_snapshot): no lock guards them. */
    uint64_t sectors_read, sectors_written;
    uint64_t io_errors;
    uint64_t plug;                      /* new at every block_register: the
                                         * same name with another number is
                                         * another stick (SYS_VOLUME)       */
    char     last_place[40];            /* where the disk service last mounted
                                         * it ("" = /diskN): a mount by hand
                                         * after an eject goes back there   */
    uint64_t lost_writes;               /* whole disks: unwritten blocks that
                                         * were dropped (block_discard_failed);
                                         * the disk stays read-only, and every
                                         * block_sync of it fails (atomic)  */
    uint64_t failed_blocks;             /* whole disks: blocks whose writes
                                         * failed, kept in the cache (WHEN
                                         * WRITES FAIL); changed under the
                                         * cache's lock, read atomically    */
    bool     write_failed;              /* whole disks: held read-only for
                                         * them; also closes the boot stick's
                                         * own space (atomic)               */
    bool     write_failed_ro;           /* ... and it was writable before:
                                         * read_only was set for this alone,
                                         * so a retry that writes everything
                                         * may make it writable again       */
    bool     write_retrying;            /* block_retry_failed is at work    */
    uint64_t read_ahead_next;           /* whole disks: block after the
                                         * last read (sequential hint; a
                                         * relaxed atomic, see transfer)   */
    bool     unflushed;                 /* whole disks: written since the
                                         * last cache flush (cache_lock)   */
    uint64_t flush_started, flush_done, flush_ok;
                                        /* whole disks: FLUSH GENERATIONS
                                         * (block.c sync_disks): flushes
                                         * decided on, the newest ended,
                                         * the newest that worked
                                         * (cache_lock)                    */
    /* Whole disks, the cache's part (block.c; set up at its first use or
     * block_register, whichever comes first - drivers allocate disks
     * zeroed): */
    bool     cache_ready;               /* set up (release / acquire)      */
    struct list_node cache_dirty;       /* its dirty blocks (cache_lock)   */
    uint64_t cache_dirty_blocks;        /* how many (cache_lock)           */
    uint64_t cache_written;             /* writebacks done: changed under
                                         * cache_lock, read atomically by
                                         * read-ahead (block.c)            */
    struct mutex cache_sync;            /* one writeback pass at a time
                                         * (block_sync; K379)              */
    bool     said_bitlocker;            /* storage logged it once (storage.c) */
    bool     ejected;                   /* unmounted by the person: not
                                         * mounted again by itself (storage.c) */
    uint64_t boot_end;                  /* whole disks: the stick Kovalen
                                         * started from - sectors below this
                                         * hold its boot partitions and are
                                         * never written (bootdisk.c); 0 =
                                         * another disk                    */
    bool     boot_said;                 /* whole disks: bootdisk.c logged
                                         * its mark (not before the scan:
                                         * the name may still change)      */
    bool     table_write_open;          /* whole disks: ptable_write is
                                         * writing a table it checked keeps
                                         * the boot partitions (bootdisk.c) */
    bool     boot_gate;                 /* whole disks: read-only ONLY because
                                         * the boot option that allows writing
                                         * it is missing (a USB disk without
                                         * usbdisk=rw), 512-byte sectors - set
                                         * by the driver. Only such a disk can
                                         * have an own space (below)        */
    uint64_t own_start;                 /* whole disks: the boot stick's OWN
                                         * SPACE starts here - the first whole
                                         * MiB after its boot partitions; 0 =
                                         * none. Set by bootdisk_mark; see
                                         * "THE BOOT STICK'S OWN SPACE"      */
    uint64_t own_table_end;             /* whole disks: while ptable_write
                                         * adds the partition in the own space
                                         * (bootdisk_check_own_table passed):
                                         * sectors [1, this) - the main GPT -
                                         * may be written around the cache;
                                         * 0 = closed                       */
    bool     claimed;                   /* whole disks: being changed by the
                                         * disk manager (block_claim)       */
    bool     reattaching;               /* whole disks: the hardware went
                                         * away and the driver waits for it
                                         * to come back (USB, K710): its
                                         * reads and writes wait meanwhile
                                         * (atomic). The flusher and the
                                         * room-making writeback pass it by
                                         * (block_waiting)                 */
    struct block_device *below;         /* stacked disks: the device its
                                         * driver writes to (an encrypted
                                         * volume's `under`; it holds a
                                         * reference). NULL otherwise      */
    bool     stacked;                   /* whole disks: its driver writes to
                                         * another device THROUGH this cache
                                         * (an encrypted volume). Its dirty
                                         * blocks are never written back to
                                         * make room for a plain disk's: that
                                         * write would come back into the
                                         * cache from inside the driver     */
};

/* Set up the cache and start the flusher thread. Needs the scheduler. */
void block_init(void);

/*
 * Make a whole disk known (its name must be unique). The caller keeps
 * ownership of `dev` and must not free it while it is registered.
 * Returns 0 or -EEXIST.
 */
int  block_register(struct block_device *dev);
/*
 * Remove a disk (and its partitions). Its cached data is DISCARDED - call
 * block_sync first if it matters; blocks whose writes failed (see WHEN
 * WRITES FAIL) are lost with a loud log line. -EBUSY if it or a partition is in use
 * (mounted: a "user") or claimed. Otherwise the disk and its partitions
 * leave the list at once - nobody can find them any more - and then this
 * WAITS until every reference (block_get) to the disk and its partitions
 * has been given back; only then may the caller free `dev`. So: never
 * call it while holding a reference to the disk, or a lock that someone
 * holding a reference may be waiting for (the storage lock). A partition
 * still referenced is freed by its last block_put.
 * The wait is BOUNDED for a disk whose driver has ops->release (K1174: a
 * leaked reference never hangs an unplug): past BLOCK_UNREGISTER_WAIT_MS
 * the holders are named in the log and this returns
 * BLOCK_UNREGISTER_LATER - the disk is gone from the list and fails every
 * read and write its driver gets, but the caller must NOT free `dev`: the
 * block layer calls ops->release once the last reference is back.
 * Without ops->release it waits as long as it takes, saying who holds the
 * disk every BLOCK_HOLDERS_TELL_MS.
 */
#define BLOCK_UNREGISTER_WAIT_MS 5000
#define BLOCK_HOLDERS_TELL_MS    30000
#define BLOCK_UNREGISTER_LATER   1
int  block_unregister(struct block_device *dev);
/* Tests only: the bound above, in ms (0: back to BLOCK_UNREGISTER_WAIT_MS). */
void block_test_unregister_wait(uint32_t ms);
/* The holders of whole disk `disk` as "name xN, ..." in out[size], for the
 * log (K1174); "" when nobody holds it. */
void block_describe_holders(struct block_device *disk, char *out, size_t size);

/*
 * A counter that changes whenever a device appears or goes, partitions are
 * rescanned, or a file system is mounted or unmounted - a folder shown
 * elsewhere (vfs_bind: /home on a disk) too (block_changed). A
 * program that shows the disks (the Disks app) asks for it a few times a
 * second and only describes everything again when it moved.
 */
uint64_t block_generation(void);
void     block_changed(void);

/*
 * CLAIMING A DISK
 * While the disk manager (fs/diskman.c) changes a disk - writes its
 * partition table, formats or resizes one of its volumes - nothing else
 * may start using it: no mount (storage.c checks), no shell `format`, no
 * unregistering (a USB stick pulled out waits, see block_unregister). A
 * claim is not a "user" (block_get_user): the claimer itself still
 * formats and rescans the disk, which refuse disks with users.
 * block_claim: 0, or -EBUSY if it is claimed already. Whole disks only.
 */
int  block_claim(struct block_device *disk);
void block_unclaim(struct block_device *disk);
/* Is `dev`'s disk claimed? */
bool block_claimed(const struct block_device *dev);
/* The shutdown (shell/power.c, audit 13): wait until no disk is claimed
 * (the one changing it is done), or until the tick `deadline`. 0, or
 * -ETIMEDOUT with the name of a disk still claimed in name[size]. */
int  block_wait_unclaimed(uint64_t deadline, char *name, size_t size);

/*
 * Read sectors straight from the DRIVER, around the cache: what the disk
 * really holds. For checking that something written (and synced) arrived
 * - reading through the cache would just return our own copy. Any range
 * of a whole disk; reads whole 4 KiB blocks underneath (as the cache does,
 * so drivers with 4 KiB sectors work). Thread context.
 */
int  block_read_device(struct block_device *disk, uint64_t lba, size_t count, void *buffer);
/* A FILE'S DATA, for a file system's read of file contents only (never
 * its own bookkeeping): block_read - or, while the thread reads a
 * FILE_FROM_MEDIA file (K4, fs/vfs.c), what the disk itself holds,
 * around the cache, leaving the cache as it was. A block still dirty in
 * the cache reads as the disk has it (older): that is the point of a
 * verify. Metadata must keep going through block_read: drivers keep
 * copies of it (a FAT window, extent blocks), and a copy read around the
 * cache could be older than the cache's and be written back later. */
int  block_read_file_data(struct block_device *dev, uint64_t lba, size_t count, void *buffer);
/* Is this thread in a FILE_FROM_MEDIA read (block_read_file_data goes to
 * the disk)? For a driver that keeps a data buffer: not to keep it. */
bool block_reading_from_media(void);
/* How many such reads went to the disk since boot - for the tests. */
uint64_t block_media_reads(void);

/*
 * Read sectors of a disk OR A PARTITION straight from the driver, around
 * the cache and exactly the sectors asked - for imaging a failing disk
 * (`image`), where one bad sector must not fail the 4 KiB block around
 * it, and a whole disk read must not push everything else out of the
 * cache. Never writes. Single sectors may fail on disks whose own sectors
 * are 4 KiB (-EIO, as a bad sector does): read in multiples of 8 sectors
 * from a multiple of 8 on the whole disk where that matters. 0, -EINVAL
 * (outside the device), -EIO. Thread context.
 */
int  block_read_uncached(struct block_device *dev, uint64_t lba, size_t count, void *buffer);

/*
 * Read or write `count` sectors of a disk or a partition PAST THE CACHE
 * (block.c), and leave no clean cached copy of them behind - for data
 * that is cached elsewhere already: an encrypted volume's data area
 * (block/crypt.c), whose plain text the volume's own blocks hold (K378).
 * Same contract as block_read / block_write: any range inside the device,
 * the same write gates, the same errors, charged the same way. Coherent
 * with the cache: a cached block of the range is never older than the
 * disk afterwards, and a dirty one never goes out over newer data. Whole
 * 4 KiB blocks of the disk go straight to the driver, up to 64 KiB per
 * command; a range that isn't whole blocks goes through the cache. A
 * write reaches the disk before this returns; block_sync of the disk
 * then flushes the disk's own write cache. Thread context.
 */
int  block_read_direct(struct block_device *dev, uint64_t lba, size_t count, void *buffer);
int  block_write_direct(struct block_device *dev, uint64_t lba, size_t count,
                        const void *buffer);

/*
 * For a task manager (SYS_DISK's DISK_IO): every WHOLE disk's traffic
 * counters, copied while the device list is locked - so a disk that is
 * unplugged meanwhile is either fully in the copy or not at all, never a
 * pointer to something freed. Returns how many were written (<= max).
 */
struct block_io_info {
    char     name[BLOCK_NAME_MAX];
    uint64_t sectors;
    uint64_t sectors_read, sectors_written;
    uint64_t io_errors;
    uint8_t  bus;                       /* enum block_bus                   */
    bool     read_only;
    uint64_t failed_blocks;             /* unwritten blocks kept (4 KiB
                                         * each: WHEN WRITES FAIL)          */
    bool     waiting;                   /* gone for a moment, waited for
                                         * (block_waiting, K710)          */
};
size_t block_io_snapshot(struct block_io_info *out, size_t max);

/*
 * REFERENCES
 * A disk can go at any moment (a USB stick pulled out), and a partition
 * device goes whenever its disk's partitions are read again. So a device
 * found by name or in a listing comes with a REFERENCE: until it is given
 * back with block_put, the device's memory stays valid - its name, size,
 * parent and so on can be read, and reading it just fails or returns
 * stale data if it has been unregistered meanwhile. block_unregister
 * waits for the references; a removed partition is freed by the last
 * put. A reference is not a "user": it does not keep a disk from being
 * unregistered or repartitioned, only from being freed. Hold one for as
 * long as the pointer is used, and no longer (an unplugged stick's
 * thread waits for it).
 */
/* Look up a device by name and take a reference; NULL if none. */
struct block_device *block_get(const char *name);
/* One more reference to a device the caller already holds one on. */
void block_hold(struct block_device *dev);
/* Give a reference back (NULL is ignored). */
void block_put(struct block_device *dev);
/* Is there a device of this name right now? */
bool block_exists(const char *name);
/* Is this very device on the list (registered, not unregistered since)?
 * For the test harness (test/ktest_disk.c: a wrapper is unwrapped only
 * from a disk nothing can write through any more). */
bool block_registered(const struct block_device *dev);
/* For listings: the devices, disks each followed by their partitions,
 * each with a reference; give them back with block_put_all. */
size_t block_get_all(struct block_device **out, size_t max);
void   block_put_all(struct block_device **list, size_t count);

/*
 * Read or write `count` sectors starting at `lba`, through the cache.
 * The range must lie inside the device. Returns 0, -EINVAL (outside the
 * device), -EROFS (read-only), or -EIO (the disk failed).
 * Thread context only (may sleep).
 */
int  block_read(struct block_device *dev, uint64_t lba, size_t count, void *buffer);
int  block_write(struct block_device *dev, uint64_t lba, size_t count, const void *buffer);

/*
 * THE BOOT STICK'S OWN SPACE (PLAN.md K171)
 * A USB disk started without usbdisk=rw is read-only - with ONE exception,
 * decided here, at the block layer, for every write (block_write and the
 * cache's write-back, and again by the USB driver): the stick Kovalen
 * started from may be written from `own_start` (the first whole MiB after
 * its boot partitions) to its end. That is where Kovalen keeps the files
 * (session/keepfiles.h). It holds only when ALL of these are true:
 *   - the disk is read-only only because of the boot gate (boot_gate: a
 *     USB disk, not write-protected, no writes lost, 512-byte sectors);
 *   - bootdisk.c marked it as the disk the boot loader read the kernel
 *     from BY ITS GPT DISK GUID (not an MBR id, not a CD), with a GPT
 *     whose main copy is good, and set own_start;
 *   - no other disk now registered is marked as the boot disk too (two
 *     sticks from the same ISO, or anything else with that GUID: K173);
 *   - the whole range lies at or after own_start.
 * Sector 0, the boot partitions and every other disk stay as read-only as
 * before. The partition table that makes the partition there is the
 * one write below own_start: bootdisk_check_own_table and ptable_write
 * (the main GPT only, around the cache, never sector 0).
 */
/* May [sector, sector + count) of whole disk `disk` be written although
 * the disk is read-only? (Takes the device list's lock.) */
bool block_own_space(struct block_device *disk, uint64_t sector, uint64_t count);
/* Does the exception hold for `disk` at all now? */
bool block_own_space_active(struct block_device *disk);

/* Is `disk` (a whole disk) the one Kovalen started from - marked by
 * block/bootdisk.c (boot_end) from the bootloader's id, present, no other
 * present disk marked too, and no two seen at once in this boot (TWINS OF
 * THE BOOT DISK, block.c)? What fs/storage.c's system disk rule asks. */
bool block_is_the_boot_disk(const struct block_device *disk);
/* bootdisk.c, after marking `disk`: another present disk marked too sets
 * the boot-long twin mark, loudly. */
void block_boot_mark_check(struct block_device *disk);
/* Were two disks with the boot id seen at once in this boot? */
bool block_boot_twins_seen(void);
/* Tests only: set or clear that mark (to put back what they found). */
void block_test_set_boot_twins_seen(bool seen);
/* May all of `dev` (a disk or a partition) be written? Not read-only, or
 * a partition entirely in its disk's own space. */
bool block_writable(struct block_device *dev);
/* For drivers, the check next to the hardware (no locks): may this write
 * of the driver's disk go out? Writable disks: yes; a read-only one only
 * in its own space, or in the open window of the main GPT. */
bool block_driver_may_write(const struct block_device *disk, uint64_t lba, size_t count);
/* ptable_write's write of the boot stick's main GPT (header and entries,
 * one command) while own_table_end is open: straight to the driver,
 * exactly these sectors - so sector 0, which shares a cache block with
 * them, is never written - and the cached copies updated, holding them
 * (locked) from before the write to after, so no writeback of an older
 * copy can land on top of it. -EROFS outside [1, own_table_end). */
int  block_write_own_table(struct block_device *disk, uint64_t lba, size_t count,
                           const void *buffer);

/* Write every dirty block of `dev`'s disk (NULL: of all registered disks)
 * and flush the disks' own caches. One writeback pass of a disk runs at a
 * time: a sync that meets another one of the same disk waits for it, then
 * writes what is left - so both still write in clustered runs (K379). 0 or -EIO if anything could not be written - or
 * was not written before and is still kept (WHEN WRITES FAIL), or was
 * lost. A stacked disk (an encrypted volume) is always flushed: its flush
 * syncs the disk under it, so its sync also says when that one failed. */
int  block_sync(struct block_device *dev);

/*
 * WHEN WRITES FAIL (above). Both act on `dev`'s whole disk, from thread
 * context, with a reference held; they are the disk manager's jobs
 * (DISK_OP_RETRY_WRITES / DISK_OP_DISCARD_WRITES, root only), which check
 * who asks - these do not.
 * block_retry_failed: write each failed block once more. 0 when none is
 * left (then the disk's own cache is flushed; a disk that was read-only
 * only because of them is writable again - never one the boot options or
 * the driver keep read-only), -EIO when some still fail (they stay kept,
 * the disk read-only again), -EBUSY while another retry runs.
 * block_discard_failed: drop them; returns the sectors lost (0: none), or
 * -EBUSY while a retry runs.
 */
int     block_retry_failed(struct block_device *dev);
int64_t block_discard_failed(struct block_device *dev);

/* At power-off, after block_sync and the unmounts: each whole disk's
 * `shutdown` (struct block_ops). Returns how many confirmed. */
int  block_shutdown_all(void);

/* The names of the whole disks that hold writes which failed or were
 * lost (failed_blocks or lost_writes: WHEN WRITES FAIL), space-separated
 * into out[size] ("" if none; a name that doesn't fit whole is left out,
 * and "..." ends the list); returns how many such disks there are. The
 * shutdown names them (K1104: a failed final write is said, never "data
 * written"). Thread context. */
size_t block_unwritten_disks(char *out, size_t size);

/*
 * The periodic flusher normally writes only the block cache. Filesystems
 * keep some state of their own in memory (FAT keeps its current FAT sector
 * and the free-cluster counters), which a plain cache flush would never
 * reach: after a power cut the directory entries would be on disk but the
 * FAT sectors that make them valid would not. So the layer above (the VFS)
 * registers its "sync everything" here, and the flusher calls it first;
 * the block layer itself stays unaware of filesystems.
 */
void block_set_sync_hook(int (*hook)(void));
/* `hook` is called after every block_changed (the disk service waits on
 * it: fs/diskservice.c; the firewall's thread looks where /home is now:
 * net/firewall.c). Must not sleep. Hooks stay for the boot; 0, or
 * -ENOSPC when every slot (4) is taken. */
int  block_add_change_hook(void (*hook)(void));

/* Mark a device as in use (e.g. mounted) / no longer in use. A device in
 * use can't be unregistered, repartitioned or formatted. */
void block_get_user(struct block_device *dev);
void block_put_user(struct block_device *dev);
bool block_in_use(struct block_device *dev);   /* it, its disk or a partition */

/*
 * Partitions (partition.c). Read the partition table of a whole disk and
 * register a device for each partition: "<disk>p<number>", numbered the
 * way Linux numbers them - by their place in the table, so a name stays
 * the same when another partition is added or deleted: GPT entry n is
 * pn, MBR primary slots are p1-p4 and logical partitions p5, p6, ...
 * Existing partition devices are removed first (-EBUSY if one is in use).
 * Returns the number of partitions found, or an error.
 */
int  block_scan_partitions(struct block_device *disk);
/* Log the partitions found on `disk` (after block_scan_partitions). */
void block_log_partitions(struct block_device *disk);
/* Remove a disk's partition devices (-EBUSY if one is in use). */
int  block_remove_partitions(struct block_device *disk);
/* Write a new partition table: ONE partition covering the whole disk
 * (from sector 2048 - 1 MiB, the usual alignment), with MBR type 0x0C
 * (FAT32). Destroys whatever was on the disk. Then rescans. */
int  block_create_single_partition(struct block_device *disk);

struct block_cache_stats {
    uint64_t blocks, max_blocks, dirty;
    uint64_t hits, misses, writebacks;
    uint64_t clustered_reads, clustered_writes;   /* multi-block commands */
    uint64_t failed;            /* quarantined: writes failed, kept       */
    uint64_t cap_waits;         /* times a thread waited at the hard cap  */
    uint64_t waiting;           /* threads waiting there now              */
};
void block_cache_stats(struct block_cache_stats *out);
/*
 * The cache's size: max_blocks is where it starts reusing blocks; past
 * twice that (THE HARD CAP, block.c) a thread waits for a block to be
 * given back. Set at block_init from the RAM; this sets it (at least 4)
 * and returns the old value - for tests, which must put it back.
 */
uint64_t block_cache_set_limit(uint64_t max);
/* Free every cached block that is clean and unused (dirty ones stay: call
 * block_sync first). Returns how many. For leak tests that compare memory
 * before and after disk work: the cache otherwise keeps what it read. */
size_t block_cache_drop_clean(void);
/*
 * MEMORY PRESSURE (K654). The cache's clean blocks are a copy of what is
 * on the disk: when RAM runs short they are given back, like the page
 * cache's clean pages (mm/reclaim.h asks both). block_cache_reclaim frees
 * up to `want` clean blocks nobody is using, least recently used first,
 * and returns how many (blocks hit lately last, a bounded walk). With
 * `may_wait` it waits for the cache's lock - for a program's page fault,
 * which must not fail while clean blocks are there; otherwise (the page
 * allocator's shortage handler, ramfs) it only TRIES it, so it can be
 * called from inside an allocation too. A thread that holds the lock
 * already (new_block allocates under it) never waits: 0 when the lock is
 * busy that way or nothing is clean.
 * block_cache_clean_blocks is how many blocks that could give back now
 * (a snapshot, unlocked: blocks in use at the moment are counted too).
 */
size_t block_cache_reclaim(size_t want, bool may_wait);
size_t block_cache_clean_blocks(void);
/* Take (true) or give back (false) the cache's lock: for the test that a
 * program's reclaim waits for it. */
void block_cache_hold_lock_for_tests(bool hold);

/* Throw out every cached block of a disk that was never registered and
 * is about to be freed by its driver (a disk made and formatted, then
 * given up). Its dirty blocks are dropped unwritten: the disk itself is
 * going away. block_unregister does this for a registered disk. May
 * sleep (waits for a writeback in flight). */
void block_cache_forget_disk(struct block_device *dev);
/* How many cached blocks (failed ones included) belong to the whole disk
 * `disk` - for tests and diagnostics. `disk` is only compared, never
 * followed, so it may be a disk already freed. */
size_t block_cache_blocks_of(const struct block_device *disk);

/*
 * A DISK THAT COMES BACK (K710; drivers/usb/msc.c). A USB disk whose
 * controller was reset, or whose bus dropped for a moment, comes back as
 * a new USB device. Before its driver takes it for the disk it was (and
 * lets the kept writes go to it), it checks that the content is the
 * same: these help.
 * block_sample_clean: up to `max` of whole disk `disk`'s CLEAN cached
 * blocks (most recently used first; ones in use at this moment are
 * skipped), copied with their place - each is what the disk held when it
 * was read or last written. Returns how many. Thread context.
 * block_has_unwritten: does the cache hold data of `disk` that the disk
 * does not have yet (dirty, or kept after failed writes)?
 */
struct block_sample {
    uint64_t lba;                       /* first sector                     */
    uint32_t sectors;                   /* 8, or fewer at the disk's end    */
    uint8_t  data[8 * SECTOR_SIZE];
};
size_t block_sample_clean(struct block_device *disk, struct block_sample *out, size_t max);
bool   block_has_unwritten(struct block_device *disk);
/* While such a disk is away, its reads and writes wait (up to the
 * driver's time-out, ~38 s for USB). block_waiting: is `dev`'s disk, or a
 * disk it is stacked on (an encrypted volume's), away right now
 * (`reattaching`)? Such a disk is passed by where waiting for it would
 * hold up the other disks: the flusher's writeback and flush
 * (block_sync_background), and the writeback that makes room in the
 * cache (a dirty block of it is not reused). An explicit block_sync of
 * it, or of every disk, still waits: whoever asked wants to know. */
bool   block_waiting(const struct block_device *dev);
/* The PHYSICAL disk under `dev`: a partition's disk, and through stacked
 * devices (an encrypted volume's `below`) down to the whole disk at the
 * bottom - what "the same disk" means where a disk being rescued must
 * never be written (`recover`, `image`; audit 13). `dev` itself for a
 * plain whole disk. No reference is taken: each device of the stack
 * holds one on the device below it, so the result lives as long as the
 * caller's reference to `dev`. NULL for NULL. */
struct block_device *block_physical_disk(struct block_device *dev);
/* A driver is about to wait for its disk to come back (msc.c: a command
 * met the loss, or the disk is away). If the thread is the flusher on
 * duty, it hands its rounds to a spare flusher thread first (block.c,
 * THE FLUSHER HANDS ITS ROUNDS ON, K1142): a disk that dropped in the
 * middle of the flusher's write must not hold up the other disks'
 * writeback. Any other thread: nothing. Thread context, no spinlock
 * held. block_test_flusher_handovers counts the hand-overs (tests). */
void     block_will_wait(void);
uint64_t block_test_flusher_handovers(void);
/* Data the disk took may be lost, and nobody can say which (K711: a USB
 * disk back from a drop with writes from before it that could not all
 * be checked): counted in lost_writes as `blocks` (at least 1), like data
 * dropped by block_discard_failed (WHEN WRITES FAIL). The disk turns
 * read-only - still readable - and every block_sync of it, and of a
 * volume on it, says -EIO until it is plugged in again or Kovalen
 * restarts. Thread context. */
void   block_mark_lost(struct block_device *dev, uint64_t blocks);
/* block_sync(NULL) for the background flusher (and vfs_sync_background):
 * the disks that are away are passed by, their data kept for later. */
int    block_sync_background(void);
/* Kovalen is shutting down (storage_shutdown sets it first): a driver
 * waiting for a disk to come back stops waiting - the disk is lost now,
 * so the last sync does not sit out its time-out. Tests set it back. */
void   block_set_shutting_down(bool stopping);
bool   block_shutting_down(void);

/* Ramdisks (ramdisk.c): memory pages are only taken when written. */
struct block_device *ramdisk_create(const char *name, uint64_t sectors);
void ramdisk_destroy(struct block_device *dev);   /* after block_unregister */

#endif
