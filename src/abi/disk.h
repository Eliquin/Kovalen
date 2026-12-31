/*
 * abi/disk.h - SYS_DISK: the disks, their partition tables, and changing
 * them. What the Disks app (user/programs/disks/) is built on; the kernel
 * side is fs/diskman.c (the work) and proc/syscall_disk.c (the checks).
 *
 *   op            a                            b                      returns
 *   DISK_STATUS   struct disk_status *out      0                      0
 *   DISK_LIST     struct disk_info *out        max entries            how many disks
 *   DISK_LAYOUT   const char *disk             struct disk_layout *out 0
 *   DISK_START    struct disk_request *req     0 or a plug number     job id (> 0)
 *   DISK_JOB      uint64_t job id              struct disk_job *out   0
 *   DISK_CANCEL   uint64_t job id              0                      0
 *   DISK_REFRESH  0                            0                      0
 *   DISK_IO       struct disk_io *out          max entries            how many disks
 *   DISK_KEEP_INFO   struct disk_keep_info *out  1: asked at root's login 0
 *   DISK_KEEP_CHOOSE DISK_KEEP_NOT_NOW / _NEVER / _ASK_AGAIN  0       0
 *   DISK_KEEP_START  struct disk_keep_request *req  0                0
 *   DISK_KEEP_STATUS struct disk_keep_status *out   0                0
 *   DISK_HOMES_STATUS   struct disk_homes_status *out    0           0
 *   DISK_HOMES_SETUP    struct disk_homes_request *req   0           0
 *   DISK_HOMES_RECOVERY struct disk_homes_request *req   struct disk_homes_key *out  0
 *   DISK_HOMES_RELEASE  struct disk_homes_busy *out (or 0)  0       0
 *   DISK_HOMES_ATTACH   struct disk_homes_request *req   0           0
 *   DISK_PLUG     const char *disk             0                      plug number (> 0)
 *
 * LOOKING (anyone)
 * The kernel keeps a DESCRIPTION of every disk: its partition table, the
 * partitions with their file systems, labels, mount points and how full
 * they are, and the free space between them. A kernel thread ("disk
 * watcher") builds it again whenever something changes - a USB stick
 * plugged in or out, a mount, a partition table written - and once in a
 * while for the fill levels. Asking for it never touches a disk, so it
 * never waits: a program can ask several times a second.
 *   DISK_STATUS  cheap: `serial` changes whenever the description does;
 *                only then is it worth asking for the list and layouts.
 *   DISK_LIST    one disk_info per disk (max 0: just count).
 *   DISK_LAYOUT  one disk in full: -ENODEV if there is no such disk.
 *   DISK_REFRESH describe everything again now (e.g. after copying
 *                files, for the fill levels).
 *   DISK_IO      how much each whole disk has read and written since it
 *                appeared, and how many of its transfers failed (max 0:
 *                just count). The counters only grow, so a task manager
 *                gets "MB/s" from two samples. Counted where the block
 *                layer talks to the driver - data served from the cache
 *                is not disk traffic, and is not counted.
 *
 * CHANGING (root only: -EPERM for everyone else)
 * DISK_START hands a disk_request to the kernel's disk worker and returns
 * at once with a job id; the work (which can take minutes: formatting a
 * big partition, checking one) happens in the background while the
 * program keeps drawing. DISK_JOB tells how far it is (phase, progress
 * 0-1000) and, at the end, the result in numbers and words. Only one job
 * runs at a time (-EBUSY while one does; -ESHUTTINGDOWN once the computer
 * is shutting down, K1106 - not "busy": it won't pass in this boot). A job
 * the worker picks up after the shutdown began ends cancelled, nothing
 * done; a repair running when it begins stops at a safe point (K1212:
 * DISK_JOB_CANCELLED, what it fixed so far written). DISK_START checks only the form
 * of the request (and the rights); EVERYTHING else is checked by the
 * worker before it writes a single sector, against the disk as it is at
 * that moment - a refusal is then the job's result, with the reason in
 * its `message`. When DISK_START itself refuses, req->reply says why.
 *
 * THAT VERY DISK (review r3, finding 16). A request names a disk by its
 * name ("usb0"), and a stick pulled out and another plugged in may get
 * the same name between the person's choice and the job. DISK_PLUG
 * (anyone) gives the disk's PLUG NUMBER: new at every plug-in, never
 * reused while Kovalen runs (-ENODEV: no such whole disk). A program reads
 * it before and after DISK_LAYOUT (the same number twice: the layout is
 * that disk's) and passes it as DISK_START's second argument: the job
 * then runs on that disk only - -ESTALE at once (req->reply says why)
 * when the name belongs to another disk already, or as the job's result,
 * nothing written, when the disk is swapped before the job runs. 0 keeps
 * the old meaning: any disk of that name when the job runs.
 *
 * KEEPING FILES ON THE BOOT STICK (session/keepfiles.h)
 * The four DISK_KEEP_* calls are the "Keep your files on this stick?"
 * offer: an encrypted space (`homes setup`) in a new partition after the
 * boot partitions of the stick Kovalen started from - that stick only,
 * which the KERNEL picks (block/bootdisk.c); no call names a disk.
 * KEEP_INFO (anyone) says whether it can be offered and why not. The
 * rest is root's (-EPERM): CHOOSE records "not now" (this boot) or "don't
 * ask again" (on the stick itself), START begins the setup in the
 * background with root's password (checked first: -EACCES), STATUS
 * follows it and hands over the recovery key ONCE, at its end.
 *
 * WHERE THE HOMES ARE (session/homes.h, session/vault.h; G8d stage 4)
 * What the kernel shell's `homes` did, for the `homes` program. All of
 * it is root's (-EPERM), never an agent's (-EACCES, also refused by the
 * agent gate), and every request with a password is copied once and its
 * password wiped in the kernel's copy at once.
 *   HOMES_STATUS    where /home is, and for encrypted homes the volume,
 *                   its key slots and who has one.
 *   HOMES_SETUP     `device` (a partition, never on the NVMe SSD, never
 *                   the boot partitions) becomes the encrypted volume and
 *                   everything moves in: root's password is checked
 *                   first (-EACCES); then it runs in the background as
 *                   KEEP_START does, followed with DISK_KEEP_STATUS (the
 *                   recovery key handed over once, at its end). -EEXIST:
 *                   encrypted already; -ENODEV: no such partition;
 *                   -EISDIR: a whole disk; -EROFS; -EBUSY: a setup runs.
 *   HOMES_RECOVERY  a new recovery key (the old one stops working),
 *                   with root's password (-EACCES). The out struct is
 *                   written (zeros) BEFORE the key changes, so a bad
 *                   pointer (-EFAULT) changes nothing.
 *   HOMES_RELEASE   /home and /config into memory until the next login
 *                   (the encrypted volume locked), so their disk can be
 *                   changed. -EBUSY: files are open there, and `out`
 *                   (optional) names the programs; -ENOENT: the homes are
 *                   in memory already.
 *   HOMES_ATTACH    back onto the disk now; for encrypted homes root's
 *                   password opens the volume (an empty one: they open
 *                   at the next login, and the call says -ENOKEY).
 *                   -EALREADY: not released; -ENOENT: the disk is gone.
 *
 * UNWRITTEN DATA (G5; block/block.h, WHEN WRITES FAIL)
 * When a disk keeps refusing writes, what could not be written is KEPT
 * in memory and the disk turns read-only; disk_info says how much
 * (DISK_UNWRITTEN, unwritten_bytes). Two jobs, root's like every change,
 * decide what happens to it:
 *   DISK_OP_RETRY_WRITES    disk: write it once more (the disk is
 *                           writable again when everything was written
 *                           and only this had made it read-only)
 *   DISK_OP_DISCARD_WRITES  disk, confirm = the disk's name: drop it -
 *                           that data is lost; the disk stays read-only
 *                           until it is plugged in again or Kovalen
 *                           restarts
 * Neither is refused for the disk being read-only: that is what they are
 * for.
 *
 * SAFETY RULES (fs/diskman.c enforces them; the app only mirrors them)
 *  - A read-only disk (nvme=rw / sata=rw / usbdisk=rw missing, write-protected) is
 *    never written: -EROFS.
 *  - The partition table is only changed while NOTHING on the disk is
 *    mounted or in use; a partition is only formatted, checked with
 *    repair, relabelled or resized while IT is not mounted. With
 *    DISK_REQ_UNMOUNT_FIRST the worker unmounts what is in the way first
 *    (refused - -EBUSY - for the disk holding the logged-in person's
 *    /home, or with files open).
 *  - Partitions never overlap and never leave the usable area; new ones
 *    start and end on 1 MiB boundaries.
 *  - A PROTECTED partition (another system's: EFI, Microsoft reserved,
 *    NTFS / BitLocker, Windows recovery, Linux, Apple, unknown types)
 *    is only deleted, formatted or resized when `confirm` holds its
 *    device name ("nvme0p3"); a new partition table on a disk that has
 *    partitions or a file system needs the DISK name ("sata1").
 *  - expect_start / expect_sectors must match the partition as it is:
 *    -ESTALE if it changed since the program looked.
 *  - A damaged or unusual table (overlapping entries, a broken GPT copy,
 *    a hybrid MBR) is not edited: only a new table, or for a GPT with one
 *    good copy, DISK_OP_REPAIR_TABLE (rewrite both copies from the good
 *    one).
 *  - Everything written is read back from the disk itself (around the
 *    cache) and compared; the table is read again and must say exactly
 *    what was meant. If anything fails half-way, the job's message says
 *    precisely what was done and what was not.
 */
#ifndef ABI_DISK_H
#define ABI_DISK_H

#include <stdint.h>

#define DISK_STATUS   0u
#define DISK_LIST     1u
#define DISK_LAYOUT   2u
#define DISK_START    3u
#define DISK_JOB      4u
#define DISK_CANCEL   5u
#define DISK_REFRESH  6u
#define DISK_IO       7u
#define DISK_KEEP_INFO   8u
#define DISK_KEEP_CHOOSE 9u
#define DISK_KEEP_START  10u
#define DISK_KEEP_STATUS 11u
#define DISK_HOMES_STATUS   12u
#define DISK_HOMES_SETUP    13u
#define DISK_HOMES_RECOVERY 14u
#define DISK_HOMES_RELEASE  15u
#define DISK_HOMES_ATTACH   16u
#define DISK_PLUG           17u

#define DISK_NAME_MAX   16
#define DISK_PART_MAX   32          /* partitions described per disk         */
#define DISK_GAP_MAX    (DISK_PART_MAX + 1)
#define DISK_MAX        16          /* disks described                       */
#define DISK_ALIGN      2048u       /* 1 MiB in sectors: where partitions start */
#define DISK_SECTOR     512u

/* disk_info.bus */
#define DISK_BUS_OTHER   0u
#define DISK_BUS_SATA    1u
#define DISK_BUS_NVME    2u
#define DISK_BUS_USB     3u
#define DISK_BUS_MEMORY  4u

/* disk_info.flags */
#define DISK_READ_ONLY   (1u << 0)  /* never written: read_only_reason says why */
#define DISK_REMOVABLE   (1u << 1)  /* a USB drive                           */
#define DISK_IN_USE      (1u << 2)  /* something on it is mounted / in use   */
#define DISK_BUSY        (1u << 3)  /* a job is changing it right now        */
#define DISK_SYSTEM      (1u << 4)  /* holds /home (the accounts' files)     */
#define DISK_EDITABLE    (1u << 5)  /* the table can be edited (state OK)    */
#define DISK_TABLE_FULL  (1u << 6)  /* no free entry for another partition   */
#define DISK_UNWRITTEN   (1u << 7)  /* writes failed: unwritten_bytes kept    */
#define DISK_WAITING     (1u << 8)  /* went away for a moment (a USB reset):
                                       its reads and writes wait for it to
                                       come back, or to be lost (K710)    */

/* disk_info.table */
#define DISK_TABLE_NONE     0u      /* empty: no table, no file system       */
#define DISK_TABLE_MBR      1u
#define DISK_TABLE_GPT      2u
#define DISK_TABLE_WHOLE    3u      /* a file system on the whole disk, no table */
#define DISK_TABLE_UNKNOWN  4u      /* data we don't recognise               */

/* disk_info.state: how healthy the table is (note says it in words). */
#define DISK_STATE_OK            0u
#define DISK_STATE_PRIMARY_BAD   1u /* GPT: main copy damaged, backup used   */
#define DISK_STATE_BACKUP_BAD    2u /* GPT: backup damaged/missing/moved     */
#define DISK_STATE_DAMAGED       3u /* unreadable table                      */
#define DISK_STATE_BAD_ENTRIES   4u /* entries overlap or leave the disk     */
#define DISK_STATE_UNSUPPORTED   5u /* hybrid MBR, too many partitions, ...  */
#define DISK_STATE_IO_ERROR      6u /* the disk could not be read            */

/* disk_part.fs */
#define DISK_FS_NONE      0u        /* nothing recognised (maybe empty)      */
#define DISK_FS_FAT32     1u
#define DISK_FS_NTFS      2u
#define DISK_FS_EXFAT     3u
#define DISK_FS_BITLOCKER 4u
#define DISK_FS_OTHER     5u        /* some data we can't read               */
#define DISK_FS_EXT4      6u        /* Linux's ext2/3/4 (read-only)          */
#define DISK_FS_FAT16     7u        /* FAT32's older forms (small sticks,     */
#define DISK_FS_FAT12     8u        /* camera cards): read and written       */

/* disk_part.flags */
#define DPART_PROTECTED   (1u << 0) /* another system's: why_protected       */
#define DPART_MOUNTED     (1u << 1)
#define DPART_IN_USE      (1u << 2) /* mounted, or otherwise busy            */
#define DPART_LOGICAL     (1u << 3) /* MBR logical partition (read-only here) */
#define DPART_EXTENDED    (1u << 4) /* MBR extended container (not a volume) */
#define DPART_ACTIVE      (1u << 5) /* MBR "bootable" flag                    */
#define DPART_FS_READ_ONLY (1u << 6)/* Kovalen only reads this file system   */
#define DPART_FS_DIRTY    (1u << 7) /* FAT32 not unmounted cleanly           */
#define DPART_SYSTEM      (1u << 8) /* holds /home                            */
#define DPART_WHOLE_DISK  (1u << 9) /* number 0: the disk itself, no table   */
#define DPART_FREE_KNOWN  (1u << 10)/* fs_free is valid                      */

struct disk_info {
    char     name[DISK_NAME_MAX];   /* "sata1", "nvme0", "usb0"              */
    char     model[48];
    char     read_only_reason[48];  /* "" when writable                      */
    uint64_t sectors;               /* size, in 512-byte sectors             */
    uint32_t sector_size;           /* 512                                   */
    uint32_t bus;                   /* DISK_BUS_*                            */
    uint32_t flags;                 /* DISK_*                                */
    uint32_t table;                 /* DISK_TABLE_*                          */
    uint32_t state;                 /* DISK_STATE_*                          */
    uint32_t partition_count;       /* in the layout                         */
    uint32_t gap_count;
    uint32_t max_entries;           /* 4 (MBR), 128 (GPT), 0                 */
    uint32_t used_entries;
    uint32_t mbr_signature;         /* MBR: the disk signature               */
    uint8_t  guid[16];              /* GPT: the disk GUID                    */
    uint64_t first_usable;          /* the first sector a partition may use  */
    uint64_t usable_end;            /* ... and one past the last             */
    char     note[128];             /* the table's state in words            */
    uint64_t unwritten_bytes;       /* DISK_UNWRITTEN: data kept in memory
                                     * that the disk refused (G5)           */
};

struct disk_part {
    char     device[DISK_NAME_MAX]; /* "sata1p2"; "" if not registered       */
    uint32_t number;                /* GPT: entry; MBR: 1-4, logical 5+; 0 = whole disk */
    uint32_t flags;                 /* DPART_*                               */
    uint64_t start, sectors;
    uint8_t  type_guid[16];         /* GPT                                   */
    uint8_t  unique_guid[16];       /* GPT                                   */
    uint64_t attributes;            /* GPT attribute bits                    */
    uint32_t mbr_type;              /* MBR type byte                         */
    uint32_t fs;                    /* DISK_FS_*                             */
    char     type_name[32];         /* "Microsoft basic data", "Linux", ...  */
    char     name[76];              /* GPT name (UTF-8, cut if longer)       */
    char     label[36];             /* the file system's label               */
    char     mount[64];             /* where mounted; "" if not              */
    char     why_protected[48];     /* "Windows (NTFS)", "EFI system", ...   */
    uint64_t fs_bytes;              /* the file system's size (0: unknown)   */
    uint64_t fs_free;               /* free bytes (DPART_FREE_KNOWN)         */
    uint64_t fs_max_sectors;        /* FAT32, ext4: largest size it can grow to; 0 */
    uint32_t cluster_size;          /* FAT32: bytes per cluster              */
    uint32_t reserved;
};

struct disk_gap {                   /* free space, 1 MiB aligned, >= 1 MiB   */
    uint64_t start, sectors;
};

struct disk_layout {
    struct disk_info info;
    struct disk_part parts[DISK_PART_MAX];      /* by start sector          */
    struct disk_gap  gaps[DISK_GAP_MAX];        /* by start sector          */
};

/* DISK_IO: one whole disk's traffic (partitions are counted with their
 * disk). In the block layer's order: the order the disks appeared. */
struct disk_io {
    char     name[DISK_NAME_MAX];   /* "sata0", "nvme0", "usb0"              */
    uint64_t sectors;               /* size, in 512-byte sectors             */
    uint64_t sectors_read;          /* read from the device since it appeared */
    uint64_t sectors_written;       /* written to it                         */
    uint64_t io_errors;             /* transfers the driver reported failed  */
    uint32_t bus;                   /* DISK_BUS_*                            */
    uint32_t flags;                 /* DISK_READ_ONLY, DISK_REMOVABLE,
                                       DISK_WAITING                         */
    uint64_t reserved[2];           /* 0                                     */
};
_Static_assert(sizeof(struct disk_io) == 72, "struct disk_io is ABI");

struct disk_status {
    uint64_t serial;                /* changes with the description          */
    uint64_t generation;            /* the block layer's change counter      */
    uint64_t job;                   /* the running job's id, 0 if none       */
    uint32_t disks;                 /* how many disks are described          */
    uint32_t refreshing;            /* 1: a new description is being made    */
};

/* disk_request.op */
#define DISK_OP_NEW_TABLE    1u     /* table: MBR or GPT. Wipes the disk.    */
#define DISK_OP_CREATE       2u     /* start, sectors, type (+ FORMAT, label, name) */
#define DISK_OP_DELETE       3u     /* number                                */
#define DISK_OP_FORMAT       4u     /* number (0: whole disk), label: FAT32
                                     * (or ext4 / exFAT, the flags below)    */
#define DISK_OP_SET          5u     /* number; SET_NAME / SET_TYPE / SET_LABEL */
#define DISK_OP_RESIZE       6u     /* number, sectors: grow (or shrink) with its FAT32 */
#define DISK_OP_MERGE        7u     /* number2 (deleted) merged into number  */
#define DISK_OP_CHECK        8u     /* number; REPAIR to fix                 */
#define DISK_OP_MOUNT        9u     /* number                                */
#define DISK_OP_UNMOUNT     10u     /* number                                */
#define DISK_OP_REPAIR_TABLE 11u    /* GPT with one good copy: rewrite both   */
#define DISK_OP_RETRY_WRITES   12u  /* the unwritten data: try it once more  */
#define DISK_OP_DISCARD_WRITES 13u  /* ... or drop it (confirm: the disk)    */

/* disk_request.flags */
#define DISK_REQ_FORMAT         (1u << 0)   /* CREATE: format it FAT32 too   */
#define DISK_REQ_MOUNT          (1u << 1)   /* mount it when done            */
#define DISK_REQ_REPAIR         (1u << 2)   /* CHECK: fix what can be fixed  */
#define DISK_REQ_UNMOUNT_FIRST  (1u << 3)   /* unmount what is in the way    */
#define DISK_REQ_SET_NAME       (1u << 4)   /* SET: the GPT name             */
#define DISK_REQ_SET_TYPE       (1u << 5)   /* SET: the type                 */
#define DISK_REQ_SET_LABEL      (1u << 6)   /* SET: the FAT32 label          */
/* With UNMOUNT_FIRST: only the boot stick's own boot partitions (wholly
 * below its boot_end, block.h) may be unmounted; anything else mounted on
 * the disk refuses the job (-EBUSY) before anything is unmounted. The
 * "keep your files" setup (session/keepfiles.c) asks for this. */
#define DISK_REQ_UNMOUNT_BOOT_ONLY (1u << 7)
/* FORMAT: an ext4 volume instead of FAT32 (label: up to 11 characters,
 * as for FAT32). Only with DISK_OP_FORMAT. */
#define DISK_REQ_EXT4           (1u << 8)
/* FORMAT: an exFAT volume instead (label: up to 11 characters, case kept;
 * the cluster size Windows picks). Only with DISK_OP_FORMAT, and not
 * with DISK_REQ_EXT4 (K492). */
#define DISK_REQ_EXFAT          (1u << 9)

struct disk_request {
    uint32_t op;                    /* DISK_OP_*                             */
    uint32_t flags;                 /* DISK_REQ_*                            */
    char     disk[DISK_NAME_MAX];
    uint32_t number;                /* the partition                         */
    uint32_t number2;               /* MERGE: the one that disappears        */
    uint64_t expect_start;          /* the partition as the program saw it   */
    uint64_t expect_sectors;
    uint64_t start, sectors;        /* CREATE: where; RESIZE: the new size   */
    uint32_t table;                 /* NEW_TABLE: DISK_TABLE_MBR / _GPT      */
    uint32_t mbr_type;              /* CREATE / SET_TYPE on MBR              */
    uint8_t  type_guid[16];         /* CREATE / SET_TYPE on GPT              */
    char     name[76];              /* GPT name (UTF-8, up to 36 characters) */
    char     label[12];             /* FAT32 label: up to 11 characters      */
    char     confirm[DISK_NAME_MAX];/* typed name, for protected/whole disk  */
    char     reply[160];            /* out: why DISK_START refused           */
};

/* disk_job.state */
#define DISK_JOB_QUEUED     0u
#define DISK_JOB_RUNNING    1u
#define DISK_JOB_DONE       2u      /* result 0                              */
#define DISK_JOB_FAILED     3u      /* result < 0; message says what happened */
#define DISK_JOB_CANCELLED  4u

/* disk_job.flags */
#define DISK_JOB_CAN_CANCEL (1u << 0)   /* DISK_CANCEL would stop it now     */

struct disk_job {
    uint64_t id;
    uint32_t op;                    /* DISK_OP_*                             */
    uint32_t state;                 /* DISK_JOB_*                            */
    int32_t  result;                /* 0 or -errno                           */
    uint32_t progress;              /* 0..1000                               */
    uint32_t flags;                 /* DISK_JOB_*                            */
    uint32_t reserved;
    char     disk[DISK_NAME_MAX];
    char     device[DISK_NAME_MAX]; /* the partition it worked on            */
    char     phase[64];             /* what it is doing now                  */
    char     message[256];          /* the outcome in words                  */
    char     mount[64];             /* where it ended up mounted, if it did  */
};

/* GPT partition types the app offers (the bytes as stored on disk). */
#define DISK_GUID_BASIC_DATA { 0xA2, 0xA0, 0xD0, 0xEB, 0xE5, 0xB9, 0x33, 0x44, \
                               0x87, 0xC0, 0x68, 0xB6, 0xB7, 0x26, 0x99, 0xC7 }
#define DISK_GUID_EFI_SYSTEM { 0x28, 0x73, 0x2A, 0xC1, 0x1F, 0xF8, 0xD2, 0x11, \
                               0xBA, 0x4B, 0x00, 0xA0, 0xC9, 0x3E, 0xC9, 0x3B }
#define DISK_GUID_LINUX_DATA { 0xAF, 0x3D, 0xC6, 0x0F, 0x83, 0x84, 0x72, 0x47, \
                               0x8E, 0x79, 0x3D, 0x69, 0xD8, 0x47, 0x7D, 0xE4 }

/* MBR types the app offers. */
#define DISK_MBR_FAT32      0x0Cu   /* FAT32 with LBA                        */
#define DISK_MBR_NTFS_EXFAT 0x07u
#define DISK_MBR_LINUX      0x83u
#define DISK_MBR_EFI        0xEFu


/* ------------------------------------------- keeping files on the stick -- */

/* disk_keep_info.state */
#define DISK_KEEP_NONE      0u      /* not possible here: `why` says why     */
#define DISK_KEEP_FREE      1u      /* free space after the boot partitions  */
#define DISK_KEEP_EXISTING  2u      /* a partition is there, not set up: it
                                     * can be used (it is erased)            */
#define DISK_KEEP_DONE      3u      /* the encrypted homes exist already     */

/* disk_keep_info.flags */
#define DISK_KEEP_ASK         (1u << 0) /* offer it now: root's login, and
                                         * neither "not now" this boot nor
                                         * "don't ask again"                */
#define DISK_KEEP_DECLINED    (1u << 1) /* "don't ask again" is on the stick */
#define DISK_KEEP_READ_ONLY   (1u << 2) /* the stick can't be written now:
                                         * `why` says what to do            */
#define DISK_KEEP_UNFINISHED  (1u << 3) /* EXISTING: Kovalen made it, and the
                                         * setup was cut (a power cut)       */
#define DISK_KEEP_RUNNING     (1u << 4) /* a setup is running                */
#define DISK_KEEP_IN_USE      (1u << 5) /* EXISTING: mounted or in use       */

struct disk_keep_info {
    uint32_t state;                 /* DISK_KEEP_NONE ...                     */
    uint32_t flags;                 /* DISK_KEEP_ASK ...                      */
    char     disk[DISK_NAME_MAX];   /* the boot stick ("usb0"), or ""        */
    char     device[DISK_NAME_MAX]; /* EXISTING: the partition; DONE: where  */
    uint64_t disk_sectors;
    uint64_t free_start;            /* FREE: the space after the boot        */
    uint64_t free_sectors;          /*   partitions (whole MiB)              */
    uint64_t min_sectors;           /* the smallest size offered             */
    uint64_t existing_sectors;      /* EXISTING                              */
    char     existing_what[48];     /* EXISTING: "FAT32 \"DATA\"", ...       */
    char     why[160];              /* NONE: why not; READ_ONLY: what to do  */
};

/* DISK_KEEP_CHOOSE */
#define DISK_KEEP_NOT_NOW    1u     /* not at this boot's logins again       */
#define DISK_KEEP_NEVER      2u     /* "don't ask again": kept on the stick  */
#define DISK_KEEP_ASK_AGAIN  3u     /* forget "don't ask again"              */

struct disk_keep_request {
    uint64_t sectors;               /* FREE: the size (whole MiB), 0 = all   */
    uint32_t use_existing;          /* 1: the EXISTING partition instead     */
    uint32_t reserved;              /* 0 (-EINVAL otherwise)                 */
    char     password[132];         /* root's password (wiped by the kernel's
                                     * copy at once; wipe yours)            */
};

/* disk_keep_status.state */
#define DISK_KEEP_IDLE      0u
#define DISK_KEEP_WORKING   1u
#define DISK_KEEP_FINISHED  2u      /* result 0: recovery_key holds the key
                                     * (this one time)                     */
#define DISK_KEEP_FAILED    3u      /* result < 0, message says what        */

struct disk_keep_status {
    uint32_t state;
    int32_t  result;
    uint32_t step;                  /* 1 the partition, 2 the encrypted
                                     * volume, 3 done                       */
    uint32_t moved;                 /* 1: /home is on the new volume now;
                                     * 0: it moves there at the next login  */
    char     device[DISK_NAME_MAX]; /* the partition                        */
    char     phase[128];            /* what it is doing now                 */
    char     message[256];          /* at the end: the outcome in words      */
    char     recovery_key[48];      /* FINISHED, read once; then ""          */
};


/* ------------------------------------------------ where the homes are -- */

/* disk_homes_status.flags */
#define DISK_HOMES_RELEASED     (1u << 0)   /* 'homes release': in memory    */
#define DISK_HOMES_ON_DISK      (1u << 1)   /* `where` is /home's disk folder */
#define DISK_HOMES_ENCRYPTED    (1u << 2)   /* an encrypted volume exists    */
#define DISK_HOMES_OPEN         (1u << 3)   /*   and is open                 */
#define DISK_HOMES_AES_NI       (1u << 4)   /*   with the processor's AES-NI */
#define DISK_HOMES_RECOVERY_KEY (1u << 5)   /*   one slot is a recovery key  */
#define DISK_HOMES_ROOT_IS_KEY  (1u << 6)   /* root's password is still the
                                             * recovery key (a login used it) */
#define DISK_HOMES_NAMES_CUT    (1u << 7)   /* a name list didn't fit        */

#define DISK_HOMES_NAMES 256

struct disk_homes_status {
    uint32_t flags;
    uint32_t slots_used;            /* OPEN: key slots in use               */
    uint32_t slots_max;
    uint32_t iterations;            /* OPEN: PBKDF2 rounds                  */
    uint64_t data_bytes;            /* OPEN: the volume's size              */
    char     device[DISK_NAME_MAX]; /* ENCRYPTED: the partition             */
    char     where[256];            /* ON_DISK: /home's folder on its disk  */
    char     with_key[DISK_HOMES_NAMES];    /* OPEN: who opens it, by name,
                                             * separated by spaces          */
    char     without_key[DISK_HOMES_NAMES]; /* OPEN: people without a key yet
                                             * (accounts made before setup) */
};

struct disk_homes_request {
    char     device[DISK_NAME_MAX]; /* SETUP: the partition; else ""       */
    uint32_t reserved;              /* 0 (-EINVAL otherwise)                */
    char     password[132];         /* root's (wiped by the kernel's copy;
                                     * wipe yours)                         */
};

struct disk_homes_key {
    char     key[48];               /* the new recovery key, shown once     */
};

struct disk_homes_busy {
    char     programs[200];         /* RELEASE -EBUSY: who has files open   */
};

/* Sizes fixed (K889: these had no size check; a field added or a
 * padding change must be a deliberate interface change). */
_Static_assert(sizeof(struct disk_gap) == 16, "ABI");
_Static_assert(sizeof(struct disk_homes_busy) == 200, "ABI");
_Static_assert(sizeof(struct disk_homes_key) == 48, "ABI");
_Static_assert(sizeof(struct disk_homes_request) == 152, "ABI");
_Static_assert(sizeof(struct disk_homes_status) == 808, "ABI");
_Static_assert(sizeof(struct disk_info) == 328, "ABI");
_Static_assert(sizeof(struct disk_job) == 448, "ABI");
_Static_assert(sizeof(struct disk_keep_info) == 288, "ABI");
_Static_assert(sizeof(struct disk_keep_request) == 152, "ABI");
_Static_assert(sizeof(struct disk_keep_status) == 464, "ABI");
_Static_assert(sizeof(struct disk_layout) == 12888, "ABI");
_Static_assert(sizeof(struct disk_part) == 376, "ABI");
_Static_assert(sizeof(struct disk_request) == 352, "ABI");
_Static_assert(sizeof(struct disk_status) == 32, "ABI");

#endif
