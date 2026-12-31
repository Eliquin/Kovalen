/*
 * disk_cmds_test.c - the shell's `disk` command (disk_cmds.h): its
 * parsing, and the command itself run against RAM disks of its own
 * ("ktdc1".."ktdc6") - never the test machine's disk mounted at /disk.
 * The answers to its questions are typed on the (virtual) keyboard
 * before the command runs, as a person would.
 */
#include "test/ktest.h"
#include "lib/panic.h"
#include "shell/disk_cmds.h"
#include "shell/files.h"
#include "security/security.h"
#include "fs/diskman.h"
#include "fs/storage.h"
#include "fs/vfs.h"
#include "block/block.h"
#include "input/input.h"
#include "input/tty.h"
#include "abi/input.h"
#include "abi/disk.h"
#include "proc/cred.h"
#include "sched/thread.h"
#include "mm/kheap.h"
#include "lib/string.h"
#include "lib/errno.h"

#define MIB       2048ull
#define DISK_GIB  (1024 * MIB)

/* ------------------------------------------------------------ parsing -- */

KTEST(shell_disk_reads_sizes)
{
    uint64_t s = 0;
    KCHECK(disk_parse_size("512M", &s) && s == 512 * MIB);
    KCHECK(disk_parse_size("512MiB", &s) && s == 512 * MIB);
    KCHECK(disk_parse_size("512mb", &s) && s == 512 * MIB);
    KCHECK(disk_parse_size("300", &s) && s == 300 * MIB);            /* MiB */
    KCHECK(disk_parse_size("2G", &s) && s == 2048 * MIB);
    KCHECK(disk_parse_size("1.5G", &s) && s == 1536 * MIB);
    KCHECK(disk_parse_size("2GiB", &s) && s == 2048 * MIB);
    KCHECK(disk_parse_size("1T", &s) && s == 1024 * 1024 * MIB);
    KCHECK(!disk_parse_size("0", &s));
    KCHECK(!disk_parse_size("0.1M", &s));                            /* under 1 MiB */
    KCHECK(!disk_parse_size("", &s));
    KCHECK(!disk_parse_size("G", &s));
    KCHECK(!disk_parse_size("512K", &s));
    KCHECK(!disk_parse_size("12X", &s));
    KCHECK(!disk_parse_size("2Gx", &s));
    KCHECK(!disk_parse_size("-5M", &s));
    KCHECK(!disk_parse_size("99999999999999G", &s));
}

KTEST(shell_disk_reads_subcommands_parts_and_types)
{
    KCHECK_EQ(disk_parse_subcommand("list"), DISK_SUB_LIST);
    KCHECK_EQ(disk_parse_subcommand("new-table"), DISK_SUB_NEW_TABLE);
    KCHECK_EQ(disk_parse_subcommand("create"), DISK_SUB_CREATE);
    KCHECK_EQ(disk_parse_subcommand("delete"), DISK_SUB_DELETE);
    KCHECK_EQ(disk_parse_subcommand("cancel"), DISK_SUB_CANCEL);
    KCHECK_EQ(disk_parse_subcommand("Delete"), DISK_SUB_UNKNOWN);
    KCHECK_EQ(disk_parse_subcommand("rm"), DISK_SUB_UNKNOWN);
    KCHECK(!disk_subcommand_changes(DISK_SUB_LIST));
    KCHECK(!disk_subcommand_changes(DISK_SUB_SHOW));
    KCHECK(!disk_subcommand_changes(DISK_SUB_JOBS));
    KCHECK(disk_subcommand_changes(DISK_SUB_DELETE));
    KCHECK(disk_subcommand_changes(DISK_SUB_CHECK));
    KCHECK(disk_subcommand_changes(DISK_SUB_CANCEL));

    char disk[DISK_NAME_MAX];
    uint32_t n = 0;
    KCHECK(disk_split_part("usb0p2", disk, sizeof disk, &n) && n == 2);
    KCHECK_STR_EQ(disk, "usb0");
    KCHECK(disk_split_part("nvme0p12", disk, sizeof disk, &n) && n == 12);
    KCHECK_STR_EQ(disk, "nvme0");
    KCHECK(!disk_split_part("usb0", disk, sizeof disk, &n));
    KCHECK(!disk_split_part("sata1p", disk, sizeof disk, &n));
    KCHECK(!disk_split_part("sata1p0", disk, sizeof disk, &n));
    KCHECK(!disk_split_part("p3", disk, sizeof disk, &n));
    KCHECK(!disk_split_part("", disk, sizeof disk, &n));

    static const uint8_t basic[16] = DISK_GUID_BASIC_DATA;
    static const uint8_t efi[16] = DISK_GUID_EFI_SYSTEM;
    uint8_t guid[16];
    uint32_t type = 0;
    KCHECK(disk_parse_type("basic", true, &type, guid) && memcmp(guid, basic, 16) == 0);
    KCHECK(disk_parse_type("EFI", true, &type, guid) && memcmp(guid, efi, 16) == 0);
    KCHECK(!disk_parse_type("ntfs", true, &type, guid));             /* GPT: basic */
    KCHECK(!disk_parse_type("0x07", true, &type, guid));
    KCHECK(disk_parse_type("ntfs", false, &type, guid) && type == DISK_MBR_NTFS_EXFAT);
    KCHECK(disk_parse_type("linux", false, &type, guid) && type == DISK_MBR_LINUX);
    KCHECK(disk_parse_type("0x0c", false, &type, guid) && type == 0x0C);
    KCHECK(!disk_parse_type("0x05", false, &type, guid));           /* extended */
    KCHECK(!disk_parse_type("0xEE", false, &type, guid));           /* GPT protective */
    KCHECK(!disk_parse_type("0x", false, &type, guid));
    KCHECK(!disk_parse_type("0x1g", false, &type, guid));
    KCHECK(!disk_parse_type("swap", false, &type, guid));
}

/* --------------------------------------------------------- the command -- */

static struct block_device *make_disk(const char *name, uint64_t sectors)
{
    struct block_device *dev = ramdisk_create(name, sectors);
    if (dev != NULL && block_register(dev) < 0) {
        ramdisk_destroy(dev);
        dev = NULL;
    }
    return dev;
}

/* Unmount whatever is on it, then take it away. */
static void drop_disk(struct block_device *disk)
{
    if (disk == NULL)
        return;
    storage_lock();
    struct block_device *list[64];
    size_t count = block_get_all(list, 64);
    for (size_t i = 0; i < count; i++) {
        char path[FILE_PATH_MAX];
        if ((list[i] == disk || list[i]->parent == disk) &&
            storage_mount_point(list[i], path) == 0)
            storage_unmount_locked(path);
    }
    block_put_all(list, count);
    storage_unlock();
    block_remove_partitions(disk);
    block_unregister(disk);
    ramdisk_destroy(disk);
}

/* Type `text` and Enter on the keyboard: the answer the command reads. */
static void type_line(const char *text)
{
    for (const char *p = text; *p; p++) {
        uint16_t key = KEY_NONE;
        if (*p >= 'a' && *p <= 'z')
            key = (uint16_t)(KEY_A + (*p - 'a'));
        else if (*p >= '1' && *p <= '9')
            key = (uint16_t)(KEY_1 + (*p - '1'));
        else if (*p == '0')
            key = KEY_0;
        if (key == KEY_NONE)
            continue;
        input_report_key(key, true);
        input_report_key(key, false);
    }
    input_report_key(KEY_ENTER, true);
    input_report_key(KEY_ENTER, false);
}

static void keyboard_clean(void)
{
    input_reset_state();
    tty_discard_input();
}

static struct disk_layout *describe(const char *name)
{
    struct disk_layout *l = kzalloc(sizeof *l);
    if (l != NULL && diskman_describe(name, l) < 0) {
        kfree(l);
        l = NULL;
    }
    return l;
}

static const struct disk_part *part_of(const struct disk_layout *l, uint32_t number)
{
    for (uint32_t i = 0; l != NULL && i < l->info.partition_count; i++)
        if (l->parts[i].number == number)
            return &l->parts[i];
    return NULL;
}

/* A GPT with partition 1 ([1 MiB, +sectors), FAT32 "KTDATA"), made
 * through the disk manager directly. */
static int gpt_with_partition(const char *name, uint64_t sectors)
{
    struct disk_request r;
    memset(&r, 0, sizeof r);
    r.op = DISK_OP_NEW_TABLE;
    r.table = DISK_TABLE_GPT;
    strlcpy(r.disk, name, sizeof r.disk);
    strlcpy(r.confirm, name, sizeof r.confirm);
    struct disk_job job;
    int err = diskman_run(&r, &job);
    if (err < 0)
        return err;
    memset(&r, 0, sizeof r);
    r.op = DISK_OP_CREATE;
    strlcpy(r.disk, name, sizeof r.disk);
    r.start = MIB;
    r.sectors = sectors;
    r.flags = DISK_REQ_FORMAT;
    strlcpy(r.label, "KTDATA", sizeof r.label);
    return diskman_run(&r, &job);
}

KTEST(shell_disk_creates_labels_and_deletes)
{
    struct cred before = cred_set_current(CRED_ROOT);
    keyboard_clean();
    struct block_device *disk = make_disk("ktdc1", DISK_GIB);
    KCHECK(disk != NULL);

    cmd_disk("list");
    type_line("ktdc1");
    cmd_disk("new-table ktdc1 gpt");
    struct disk_layout *l = describe("ktdc1");
    KCHECK(l != NULL && l->info.table == DISK_TABLE_GPT);
    KCHECK(l != NULL && l->info.partition_count == 0);
    kfree(l);

    type_line("ktdc1");
    cmd_disk("create ktdc1 100M fat32 KTFIRST");
    l = describe("ktdc1");
    const struct disk_part *p = part_of(l, 1);
    KCHECK(p != NULL);
    if (p != NULL) {
        KCHECK_EQ(p->start, MIB);
        KCHECK_EQ(p->sectors, 100 * MIB);
        KCHECK_EQ(p->fs, DISK_FS_FAT32);
        KCHECK_STR_EQ(p->label, "KTFIRST");
        KCHECK(p->flags & DPART_MOUNTED);                       /* like `format` */
    }
    kfree(l);
    /* A raw one after it, in the next free space. */
    type_line("ktdc1");
    cmd_disk("create ktdc1 50M raw");
    l = describe("ktdc1");
    p = part_of(l, 2);
    KCHECK(p != NULL && p->start == 101 * MIB && p->sectors == 50 * MIB);
    KCHECK(p != NULL && p->fs == DISK_FS_NONE);
    kfree(l);

    cmd_disk("show ktdc1");
    cmd_disk("label ktdc1p1 ktrenamed");        /* unmounts it first */
    cmd_disk("name ktdc1p2 scratch");
    l = describe("ktdc1");
    p = part_of(l, 1);
    KCHECK(p != NULL);
    if (p != NULL)
        KCHECK_STR_EQ(p->label, "KTRENAMED");
    p = part_of(l, 2);
    KCHECK(p != NULL);
    if (p != NULL)
        KCHECK_STR_EQ(p->name, "scratch");
    kfree(l);

    type_line("ktdc1");
    cmd_disk("delete ktdc1p2");
    type_line("ktdc1");
    cmd_disk("delete ktdc1p1");
    l = describe("ktdc1");
    KCHECK(l != NULL && l->info.partition_count == 0);
    kfree(l);

    keyboard_clean();
    drop_disk(disk);
    cred_set_current(before);
}

KTEST(shell_disk_changes_nothing_without_the_name)
{
    struct cred before = cred_set_current(CRED_ROOT);
    keyboard_clean();
    struct block_device *disk = make_disk("ktdc2", DISK_GIB);
    KCHECK(disk != NULL);
    KCHECK_EQ(gpt_with_partition("ktdc2", 100 * MIB), 0);
    uint8_t *before_bytes = kmalloc(4096), *after_bytes = kmalloc(4096);
    KCHECK(before_bytes != NULL && after_bytes != NULL);
    if (disk != NULL && before_bytes != NULL)
        KCHECK_EQ(block_read(disk, 0, 8, before_bytes), 0);

    type_line("no");
    cmd_disk("delete ktdc2p1");
    type_line("ktdc");                          /* almost */
    cmd_disk("new-table ktdc2 mbr");
    type_line("ktdc2p1");                       /* the partition, not the disk */
    cmd_disk("format ktdc2p1 other");
    type_line("");
    cmd_disk("create ktdc2 10M");

    struct disk_layout *l = describe("ktdc2");
    KCHECK(l != NULL && l->info.table == DISK_TABLE_GPT);
    KCHECK(l != NULL && l->info.partition_count == 1);
    const struct disk_part *p = part_of(l, 1);
    KCHECK(p != NULL && p->sectors == 100 * MIB);
    if (p != NULL)
        KCHECK_STR_EQ(p->label, "KTDATA");
    kfree(l);
    if (disk != NULL && after_bytes != NULL) {
        KCHECK_EQ(block_read(disk, 0, 8, after_bytes), 0);
        KCHECK_EQ(memcmp(before_bytes, after_bytes, 4096), 0);
    }
    kfree(before_bytes);
    kfree(after_bytes);
    keyboard_clean();
    drop_disk(disk);
    cred_set_current(before);
}

KTEST(shell_disk_is_roots)
{
    keyboard_clean();
    struct block_device *disk = make_disk("ktdc3", DISK_GIB);
    KCHECK(disk != NULL);
    struct cred before = cred_set_current(CRED_USER);
    /* The answer is there, so a wrong question could not hang the test. */
    type_line("ktdc3");
    cmd_disk("new-table ktdc3 gpt");
    type_line("ktdc3");
    cmd_disk("create ktdc3 100M");
    cmd_disk("cancel");
    cmd_disk("show ktdc3");                     /* looking is anyone's */
    cred_set_current(before);
    struct disk_layout *l = describe("ktdc3");
    KCHECK(l != NULL && l->info.table == DISK_TABLE_NONE);
    kfree(l);
    keyboard_clean();
    drop_disk(disk);
}

KTEST(shell_disk_says_why_a_read_only_disk_is_left_alone)
{
    struct cred before = cred_set_current(CRED_ROOT);
    keyboard_clean();
    struct block_device *disk = make_disk("ktdc4", DISK_GIB);
    KCHECK(disk != NULL);
    KCHECK_EQ(gpt_with_partition("ktdc4", 100 * MIB), 0);
    if (disk != NULL) {
        disk->read_only = true;
        strlcpy(disk->read_only_reason, "started without the boot option usbdisk=rw",
                sizeof disk->read_only_reason);
    }
    type_line("ktdc4");
    cmd_disk("delete ktdc4p1");
    type_line("ktdc4");
    cmd_disk("new-table ktdc4 gpt");
    cmd_disk("label ktdc4p1 nope");
    struct disk_layout *l = describe("ktdc4");
    KCHECK(l != NULL && l->info.partition_count == 1);
    const struct disk_part *p = part_of(l, 1);
    if (p != NULL)
        KCHECK_STR_EQ(p->label, "KTDATA");
    kfree(l);
    if (disk != NULL)
        disk->read_only = false;
    keyboard_clean();
    drop_disk(disk);
    cred_set_current(before);
}

KTEST(shell_disk_cancels_a_check)
{
    struct cred before = cred_set_current(CRED_ROOT);
    struct block_device *disk = make_disk("ktdc5", DISK_GIB);
    KCHECK(disk != NULL);
    KCHECK_EQ(gpt_with_partition("ktdc5", 900 * MIB), 0);
    KCHECK_EQ(disk_cancel_job(0), -ENOENT);                 /* nothing running */

    struct disk_request r;
    memset(&r, 0, sizeof r);
    r.op = DISK_OP_CHECK;
    r.number = 1;
    strlcpy(r.disk, "ktdc5", sizeof r.disk);
    struct cred root = CRED_ROOT;
    uint64_t id = 0;
    char reply[160];
    KCHECK_EQ(diskman_start(&r, &root, &id, reply, sizeof reply), 0);
    cmd_disk("jobs");
    int err = -EBUSY;
    for (int i = 0; i < 2000 && err == -EBUSY; i++) {
        err = disk_cancel_job(id);
        if (err == -EBUSY)
            thread_sleep_ms(1);
    }
    KCHECK(err == 0 || err == -ENOENT);                     /* stopping, or done */
    struct disk_job job;
    KCHECK_EQ(diskman_wait(id, 60000, &job), 0);
    KCHECK(job.state == DISK_JOB_DONE || job.state == DISK_JOB_CANCELLED);
    KCHECK(job.state == DISK_JOB_DONE ? job.result == 0 : job.result == -ECANCELED);
    KCHECK_EQ(disk_cancel_job(id), -ENOENT);                /* over */
    cmd_disk("jobs");

    /* Not root: refused, by the shell and by the kernel. */
    struct cred user = CRED_USER;
    KCHECK_EQ(diskman_cancel(id, &user), -EPERM);
    drop_disk(disk);
    cred_set_current(before);
}

/* ------------------------------------------------------------ format -- */

/* How many disk jobs on `disk` doing `what` the security log has since
 * `before` (diskman.c log_job). */
static unsigned disk_jobs_logged(uint64_t before, const char *disk, const char *what)
{
    struct security_event *e = kcalloc(64, sizeof *e);
    KASSERT(e != NULL);
    size_t n = security_events_copy(e, 64, before);
    unsigned count = 0;
    for (size_t i = 0; i < n; i++)
        if (e[i].kind == SECURITY_EVENT_ADMIN && strcmp(e[i].subject, disk) == 0 &&
            strstr(e[i].detail, what) != NULL && strstr(e[i].detail, "by the console") != NULL)
            count++;
    kfree(e);
    return count;
}

/*
 * Audit 13: the console's `format` goes through the disk manager like
 * `disk` and the Disks app. A whole disk: a new MBR with one FAT32
 * partition over it, mounted, and both copies of the GPT that was there
 * erased (another system must not "repair" the old table back); every
 * write a disk job. Without the disk's name typed, nothing changes.
 */
KTEST(shell_format_makes_a_whole_disk_one_volume_through_the_disk_manager)
{
    struct cred before = cred_set_current(CRED_ROOT);
    keyboard_clean();
    struct block_device *disk = make_disk("ktdc7", DISK_GIB);
    KCHECK(disk != NULL);
    KCHECK_EQ(gpt_with_partition("ktdc7", 100 * MIB), 0);
    uint64_t events_before = security_events_last();

    type_line("no");
    cmd_format("ktdc7 KTFMT");
    struct disk_layout *l = describe("ktdc7");
    KCHECK(l != NULL && l->info.table == DISK_TABLE_GPT);   /* unchanged */
    kfree(l);

    type_line("ktdc7");
    cmd_format("ktdc7 KTFMT");
    l = describe("ktdc7");
    KCHECK(l != NULL && l->info.table == DISK_TABLE_MBR);
    KCHECK(l != NULL && l->info.partition_count == 1);
    const struct disk_part *p = part_of(l, 1);
    KCHECK(p != NULL);
    if (p != NULL) {
        KCHECK_EQ(p->start, MIB);
        KCHECK_EQ(p->sectors, DISK_GIB - MIB);
        KCHECK_EQ(p->fs, DISK_FS_FAT32);
        KCHECK_STR_EQ(p->label, "KTFMT");
        KCHECK(p->flags & DPART_MOUNTED);
    }
    kfree(l);
    /* Two disk jobs, each in the security log: who asked, for what. */
    KCHECK_EQ(disk_jobs_logged(events_before, "ktdc7", "new partition table"), 1u);
    KCHECK_EQ(disk_jobs_logged(events_before, "ktdc7", "create a partition"), 1u);
    uint8_t *s = kmalloc(512);
    KCHECK(s != NULL);
    if (disk != NULL && s != NULL) {
        KCHECK_EQ(block_read(disk, 1, 1, s), 0);
        KCHECK(memcmp(s, "EFI PART", 8) != 0);
        KCHECK_EQ(block_read(disk, DISK_GIB - 1, 1, s), 0);
        KCHECK(memcmp(s, "EFI PART", 8) != 0);              /* the backup too */
    }
    kfree(s);
    keyboard_clean();
    drop_disk(disk);
    cred_set_current(before);
}

/* A protected partition (another system's: here an EFI system partition)
 * needs its own name typed after the disk's, as `disk format` asks; the
 * console's `format` once took only the partition's name. */
KTEST(shell_format_asks_for_a_protected_partitions_own_name)
{
    struct cred before = cred_set_current(CRED_ROOT);
    keyboard_clean();
    struct block_device *disk = make_disk("ktdc8", DISK_GIB);
    KCHECK(disk != NULL);
    KCHECK_EQ(gpt_with_partition("ktdc8", 100 * MIB), 0);
    struct disk_request r;
    memset(&r, 0, sizeof r);
    r.op = DISK_OP_SET;
    r.number = 1;
    r.flags = DISK_REQ_SET_TYPE;
    static const uint8_t efi[16] = DISK_GUID_EFI_SYSTEM;
    memcpy(r.type_guid, efi, 16);
    strlcpy(r.disk, "ktdc8", sizeof r.disk);
    struct disk_job job;
    KCHECK_EQ(diskman_run(&r, &job), 0);
    struct disk_layout *l = describe("ktdc8");
    KCHECK(l != NULL && part_of(l, 1) != NULL && (part_of(l, 1)->flags & DPART_PROTECTED));
    kfree(l);

    /* The partition's name alone: not enough. */
    type_line("ktdc8p1");
    type_line("ktdc8p1");
    cmd_format("ktdc8p1 KTNEW");
    keyboard_clean();
    l = describe("ktdc8");
    const struct disk_part *p = l != NULL ? part_of(l, 1) : NULL;
    KCHECK(p != NULL);
    if (p != NULL)
        KCHECK_STR_EQ(p->label, "KTDATA");
    kfree(l);

    /* The disk's name twice: not enough either - a protected partition
     * asks for its own name too (diskman's rule, kept by `format`). */
    type_line("ktdc8");
    type_line("ktdc8");
    cmd_format("ktdc8p1 KTNEW");
    keyboard_clean();
    l = describe("ktdc8");
    p = l != NULL ? part_of(l, 1) : NULL;
    KCHECK(p != NULL);
    if (p != NULL)
        KCHECK_STR_EQ(p->label, "KTDATA");
    kfree(l);

    /* The disk's name, then the partition's: formatted. */
    type_line("ktdc8");
    type_line("ktdc8p1");
    cmd_format("ktdc8p1 KTNEW");
    l = describe("ktdc8");
    p = l != NULL ? part_of(l, 1) : NULL;
    KCHECK(p != NULL);
    if (p != NULL)
        KCHECK_STR_EQ(p->label, "KTNEW");
    kfree(l);
    keyboard_clean();
    drop_disk(disk);
    cred_set_current(before);
}

/* Audit 13: the console's disk jobs are bound to the disk it asked about
 * (diskman_start_on, the plug number seen with the description): a job
 * for a disk that is another one by now - another plug under the same
 * name, a swapped stick - changes nothing. */
KTEST(shell_disk_jobs_are_bound_to_the_disk_that_was_asked_about)
{
    struct cred root = CRED_ROOT;
    struct block_device *disk = make_disk("ktdc9", DISK_GIB);
    KCHECK(disk != NULL);
    if (disk == NULL)
        return;
    struct disk_request r;
    memset(&r, 0, sizeof r);
    r.op = DISK_OP_NEW_TABLE;
    r.table = DISK_TABLE_GPT;
    strlcpy(r.disk, "ktdc9", sizeof r.disk);
    uint64_t id = 0;
    char reply[160];
    KCHECK_EQ(diskman_start_on(&r, &root, disk->plug + 1, &id, reply, sizeof reply), 0);
    struct disk_job job;
    KCHECK_EQ(diskman_wait(id, 60000, &job), 0);
    KCHECK_EQ(job.result, -ESTALE);
    KCHECK(strstr(job.message, "is another disk now") != NULL);
    struct disk_layout *l = describe("ktdc9");
    KCHECK(l != NULL && l->info.table == DISK_TABLE_NONE);  /* nothing written */
    kfree(l);
    KCHECK_EQ(diskman_start_on(&r, &root, disk->plug, &id, reply, sizeof reply), 0);
    KCHECK_EQ(diskman_wait(id, 60000, &job), 0);
    KCHECK_EQ(job.result, 0);
    drop_disk(disk);
}
