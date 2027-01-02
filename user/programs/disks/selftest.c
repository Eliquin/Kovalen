/*
 * selftest.c - `disks --selftest [DISK]`: checks the app's logic
 * (model.c) with made-up layouts, then the system call it is built on.
 *
 *   without DISK   the pure logic, and SYS_DISK's looking calls and its
 *                  refusals (bad requests, -ENODEV, malformed names)
 *   with DISK      also a whole session on that disk, as the app would
 *                  run it: a new GPT, create + format + mount, look at the
 *                  description, unmount, grow, delete - every job through
 *                  SYS_DISK, its progress followed until it ends. DISK
 *                  must be a scratch disk (the kernel test makes a RAM
 *                  disk for it); everything on it is erased.
 *
 * The exit code is the number of failed checks (0 = all passed); the
 * kernel test suite (src/fs/diskman_test.c) runs both forms.
 */
#include "disks.h"
#include "golden.h"
#include "gfx/system.h"

static int failures;
static int checks;

#define CHECK(condition)                                                     \
    do {                                                                     \
        checks++;                                                            \
        if (!(condition)) {                                                  \
            failures++;                                                      \
            printf("disks selftest: FAILED line %d: %s\n", __LINE__, #condition); \
        }                                                                    \
    } while (0)

#define CHECK_EQ(actual, expected)                                           \
    do {                                                                     \
        int64_t got_ = (int64_t)(actual), want_ = (int64_t)(expected);       \
        checks++;                                                            \
        if (got_ != want_) {                                                 \
            failures++;                                                      \
            printf("disks selftest: FAILED line %d: %s = %ld, expected %ld\n", \
                   __LINE__, #actual, (long)got_, (long)want_);              \
        }                                                                    \
    } while (0)

#define CHECK_STR(actual, expected)                                          \
    do {                                                                     \
        checks++;                                                            \
        if (strcmp((actual), (expected)) != 0) {                             \
            failures++;                                                      \
            printf("disks selftest: FAILED line %d: \"%s\", expected \"%s\"\n", \
                   __LINE__, (actual), (expected));                          \
        }                                                                    \
    } while (0)

/* ------------------------------------------------------------- words -- */

static void test_words(void)
{
    char s[32];
    format_size(0, s, sizeof s);
    CHECK_STR(s, "0 bytes");
    format_size(512, s, sizeof s);
    CHECK_STR(s, "512 bytes");
    format_size(1024 * 1024, s, sizeof s);
    CHECK_STR(s, "1 MiB");
    format_size(1536ull * 1024 * 1024, s, sizeof s);
    CHECK_STR(s, "1.5 GiB");
    format_size(300ull * 1024 * 1024, s, sizeof s);
    CHECK_STR(s, "300 MiB");
    format_size(931ull * 1024 * 1024 * 1024, s, sizeof s);
    CHECK_STR(s, "931 GiB");
    format_size(2ull << 40, s, sizeof s);
    CHECK_STR(s, "2 TiB");

    CHECK_EQ(parse_size("512"), 512 * MIB_SECTORS);
    CHECK_EQ(parse_size(" 300 MiB "), 300 * MIB_SECTORS);
    CHECK_EQ(parse_size("2G"), 2048 * MIB_SECTORS);
    CHECK_EQ(parse_size("1.5 GiB"), 1536 * MIB_SECTORS);
    CHECK_EQ(parse_size("1T"), 1024 * 1024 * MIB_SECTORS);
    CHECK_EQ(parse_size(""), 0);
    CHECK_EQ(parse_size("0"), 0);
    CHECK_EQ(parse_size("12x"), 0);
    CHECK_EQ(parse_size("100K"), 0);                /* below the unit */
    CHECK_EQ(parse_size("-5"), 0);
    CHECK_EQ(parse_size("99999999999999"), 0);      /* absurd: refused */

    CHECK_STR(bus_name(DISK_BUS_NVME), "NVMe");
    CHECK_STR(fs_name(DISK_FS_BITLOCKER), "BitLocker");
    CHECK_STR(table_name(DISK_TABLE_GPT), "GPT");
}

/* ------------------------------------------------- made-up layouts -- */

static struct disk_layout layout;

/* A 1 GiB GPT disk: p1 FAT32 (protected or not) at 1 MiB, 300 MiB; a
 * 100 MiB gap; p2 FAT32 200 MiB; the rest free. */
static void make_layout(void)
{
    memset(&layout, 0, sizeof layout);
    struct disk_info *d = &layout.info;
    strlcpy(d->name, "sata1", sizeof d->name);
    strlcpy(d->model, "Test disk", sizeof d->model);
    d->sectors = 1024 * MIB_SECTORS;
    d->bus = DISK_BUS_SATA;
    d->table = DISK_TABLE_GPT;
    d->flags = DISK_EDITABLE;
    d->max_entries = 128;
    d->partition_count = 2;
    struct disk_part *p = &layout.parts[0];
    strlcpy(p->device, "sata1p1", sizeof p->device);
    p->number = 1;
    p->start = MIB_SECTORS;
    p->sectors = 300 * MIB_SECTORS;
    p->fs = DISK_FS_FAT32;
    p->fs_max_sectors = 2000 * MIB_SECTORS;
    strlcpy(p->label, "PHOTOS", sizeof p->label);
    p->fs_bytes = 300ull << 20;
    p->fs_free = 180ull << 20;
    p->flags = DPART_FREE_KNOWN;
    p = &layout.parts[1];
    strlcpy(p->device, "sata1p2", sizeof p->device);
    p->number = 2;
    p->start = 401 * MIB_SECTORS;
    p->sectors = 200 * MIB_SECTORS;
    p->fs = DISK_FS_FAT32;
    p->fs_max_sectors = 800 * MIB_SECTORS;
    d->gap_count = 2;
    layout.gaps[0].start = 301 * MIB_SECTORS;
    layout.gaps[0].sectors = 100 * MIB_SECTORS;
    layout.gaps[1].start = 601 * MIB_SECTORS;
    layout.gaps[1].sectors = 422 * MIB_SECTORS;
}

static void test_items(void)
{
    make_layout();
    struct item items[ITEM_MAX];
    size_t n = layout_items(&layout, true, items, ITEM_MAX);
    CHECK_EQ(n, 4);
    CHECK_EQ(items[0].kind, ITEM_PART);
    CHECK_EQ(items[1].kind, ITEM_GAP);
    CHECK_EQ(items[2].kind, ITEM_PART);
    CHECK_EQ(items[2].index, 1);
    CHECK_EQ(items[3].kind, ITEM_GAP);
    CHECK_EQ(items[3].start, 601 * MIB_SECTORS);
    /* Room after p1: the 100 MiB gap; after p2: the rest. */
    CHECK_EQ(room_after(&layout, &items[0]), 100 * MIB_SECTORS);
    CHECK_EQ(room_after(&layout, &items[2]), 422 * MIB_SECTORS);
    /* p1 merges with p2 (over the gap); p2 has nothing after it. */
    CHECK(merge_partner(&layout, &items[0]) == &layout.parts[1]);
    CHECK(merge_partner(&layout, &items[2]) == NULL);
    /* An extended container is left out of the map, not the table. */
    layout.parts[1].flags |= DPART_EXTENDED;
    CHECK_EQ(layout_items(&layout, true, items, ITEM_MAX), 3);
    CHECK_EQ(layout_items(&layout, false, items, ITEM_MAX), 4);
    /* A short output array is never overrun. */
    CHECK_EQ(layout_items(&layout, false, items, 2), 2);
    /* A hostile layout (audit 17, D2): counts past the arrays and strings
     * with no end are cut where the app keeps them. */
    static struct disk_layout bad;
    memset(&bad, 'A', sizeof bad);
    bad.info.partition_count = 200;
    bad.info.gap_count = 500;
    disk_clean_layout(&bad);
    CHECK_EQ(bad.info.partition_count, DISK_PART_MAX);
    CHECK_EQ(bad.info.gap_count, DISK_GAP_MAX);
    CHECK_EQ(strlen(bad.info.name), sizeof bad.info.name - 1);
    CHECK_EQ(strlen(bad.info.note), sizeof bad.info.note - 1);
    CHECK_EQ(strlen(bad.parts[DISK_PART_MAX - 1].mount),
             sizeof bad.parts[0].mount - 1);
    CHECK_EQ(strlen(bad.parts[0].why_protected), sizeof bad.parts[0].why_protected - 1);
}

static bool can(const struct context *c, enum action a, char *why)
{
    return action_allowed(c, a, why, 160);
}

static void test_rules(void)
{
    make_layout();
    struct item items[ITEM_MAX];
    layout_items(&layout, false, items, ITEM_MAX);
    char why[160];
    struct context c = { &layout, &items[0], true, false };

    /* A FAT32 partition, root, nothing running: the usual actions. */
    CHECK(can(&c, ACT_DELETE, why));
    CHECK(can(&c, ACT_FORMAT, why));
    CHECK(can(&c, ACT_RESIZE, why));
    CHECK(can(&c, ACT_MERGE, why));
    CHECK(can(&c, ACT_CHECK, why));
    CHECK(can(&c, ACT_MOUNT, why));
    CHECK(!can(&c, ACT_UNMOUNT, why));
    CHECK_STR(why, "Not mounted");
    CHECK(!can(&c, ACT_CREATE, why));
    CHECK_STR(why, "Select free space");
    CHECK(!can(&c, ACT_REPAIR_TABLE, why));

    /* Free space: create, nothing else. */
    c.item = &items[1];
    CHECK(can(&c, ACT_CREATE, why));
    CHECK(!can(&c, ACT_DELETE, why));
    CHECK_STR(why, "Select a partition, not free space");
    CHECK(!can(&c, ACT_EDIT, why));                 /* no properties for a gap */
    CHECK_STR(why, "Select a partition, not free space");

    /* Not root: nothing, with the reason the banner gives. */
    c.root = false;
    CHECK(!can(&c, ACT_CREATE, why));
    CHECK_STR(why, "Only root can change disks");
    c.root = true;
    /* A job running: nothing. */
    c.job_running = true;
    CHECK(!can(&c, ACT_CREATE, why));
    c.job_running = false;

    /* Read-only: no writes, with the reason; mount and check still. */
    layout.info.flags |= DISK_READ_ONLY;
    strlcpy(layout.info.read_only_reason, "started without the boot option nvme=rw",
            sizeof layout.info.read_only_reason);
    c.item = &items[0];
    CHECK(!can(&c, ACT_DELETE, why));
    CHECK_STR(why, "Read-only: started without the boot option nvme=rw");
    CHECK(!can(&c, ACT_NEW_TABLE, why));
    /* Properties still open to look - for root and for anyone else - but
     * nothing in them may change. */
    CHECK(can(&c, ACT_EDIT, why));
    CHECK(!properties_editable(&c, why, sizeof why));
    CHECK_STR(why, "Read-only: started without the boot option nvme=rw");
    c.root = false;
    CHECK(can(&c, ACT_EDIT, why));
    CHECK(!properties_editable(&c, why, sizeof why));
    CHECK_STR(why, "Only root can change disks");
    c.root = true;
    CHECK(can(&c, ACT_CHECK, why));
    CHECK(can(&c, ACT_MOUNT, why));
    CHECK(!can(&c, ACT_REPAIR, why));
    layout.info.flags &= ~DISK_READ_ONLY;

    /* Mounted: unmount offered; the table ops still (unmounted first). */
    layout.parts[0].flags |= DPART_MOUNTED;
    strlcpy(layout.parts[0].mount, "/disk0", sizeof layout.parts[0].mount);
    CHECK(can(&c, ACT_UNMOUNT, why));
    CHECK(!can(&c, ACT_MOUNT, why));
    CHECK(can(&c, ACT_DELETE, why));
    /* Holding /home: not even unmounted. */
    layout.parts[0].flags |= DPART_SYSTEM;
    layout.info.flags |= DISK_SYSTEM;
    CHECK(!can(&c, ACT_UNMOUNT, why));
    CHECK(!can(&c, ACT_DELETE, why));
    CHECK(!can(&c, ACT_NEW_TABLE, why));
    CHECK(can(&c, ACT_CHECK, why));
    c.item = &items[1];
    CHECK(!can(&c, ACT_CREATE, why));               /* the table can't change */
    make_layout();
    c.item = &items[0];

    /* Merge: only if the FAT can describe both together. */
    layout.parts[0].fs_max_sectors = 400 * MIB_SECTORS;
    CHECK(!can(&c, ACT_MERGE, why));
    CHECK(strstr(why, "can only grow to 400 MiB") != NULL);
    make_layout();
    /* Not FAT32: no resize, no merge, no check. */
    layout.parts[0].fs = DISK_FS_NTFS;
    CHECK(!can(&c, ACT_RESIZE, why));
    CHECK_STR(why, "Only FAT32 and ext4 volumes can be resized");
    CHECK(!can(&c, ACT_MERGE, why));
    CHECK(!can(&c, ACT_CHECK, why));
    make_layout();
    /* Too small for FAT32. */
    layout.parts[0].sectors = 20 * MIB_SECTORS;
    CHECK(!can(&c, ACT_FORMAT, why));
    make_layout();

    /* A damaged table: no edits, but a new table; a GPT copy: repair. */
    layout.info.flags &= ~DISK_EDITABLE;
    layout.info.state = DISK_STATE_PRIMARY_BAD;
    CHECK(!can(&c, ACT_DELETE, why));
    CHECK_STR(why, "This partition table can't be changed");
    CHECK(can(&c, ACT_NEW_TABLE, why));
    CHECK(can(&c, ACT_REPAIR_TABLE, why));
    layout.info.state = DISK_STATE_BAD_ENTRIES;
    CHECK(!can(&c, ACT_REPAIR_TABLE, why));
    make_layout();
    /* A full table. */
    layout.info.flags |= DISK_TABLE_FULL;
    c.item = &items[1];
    CHECK(!can(&c, ACT_CREATE, why));
    layout.info.table = DISK_TABLE_MBR;
    CHECK(!can(&c, ACT_CREATE, why));
    CHECK_STR(why, "The table is full (MBR holds 4 partitions)");
    make_layout();
    /* Busy (a job from elsewhere changing it). */
    layout.info.flags |= DISK_BUSY;
    CHECK(!can(&c, ACT_CREATE, why));
    make_layout();
    /* Unwritten data (G5): retry and discard - on a disk read-only because
     * of it too - for root only; discard destroys and needs the name. */
    CHECK(!can(&c, ACT_RETRY_WRITES, why));
    CHECK_STR(why, "This disk has no unwritten data");
    layout.info.flags |= DISK_UNWRITTEN | DISK_READ_ONLY;
    layout.info.unwritten_bytes = 48 * 1024;
    strlcpy(layout.info.read_only_reason, "writes failed; unwritten data is kept",
            sizeof layout.info.read_only_reason);
    CHECK(can(&c, ACT_RETRY_WRITES, why));
    CHECK(can(&c, ACT_DISCARD_WRITES, why));
    CHECK(!can(&c, ACT_DELETE, why));
    CHECK(action_destroys(ACT_DISCARD_WRITES));
    CHECK(!action_destroys(ACT_RETRY_WRITES));
    CHECK(typed_confirmation(&c, ACT_DISCARD_WRITES, NULL) != NULL);
    CHECK(typed_confirmation(&c, ACT_RETRY_WRITES, NULL) == NULL);
    char loss[300];
    loss_text(&c, ACT_DISCARD_WRITES, NULL, loss, sizeof loss);
    CHECK(strstr(loss, "48 KiB") != NULL && strstr(loss, "loses it") != NULL);
    c.root = false;
    CHECK(!can(&c, ACT_RETRY_WRITES, why));
    CHECK_STR(why, "Only root can change disks");
    c.root = true;
    make_layout();
    /* No disk at all. */
    struct context none = { NULL, NULL, true, false };
    CHECK(!can(&none, ACT_NEW_TABLE, why));
}

static void test_confirmations(void)
{
    make_layout();
    struct item items[ITEM_MAX];
    layout_items(&layout, false, items, ITEM_MAX);
    struct context c = { &layout, &items[0], true, false };
    char text[300];

    /* What is lost, in words: device, size, file system, label, used. */
    loss_text(&c, ACT_FORMAT, NULL, text, sizeof text);
    CHECK_STR(text, "Everything on sata1p1 (300 MiB, FAT32 \"PHOTOS\", 120 MiB used) will be "
                    "erased.");
    loss_text(&c, ACT_DELETE, NULL, text, sizeof text);
    CHECK(strstr(text, "will be deleted. Everything on it is lost.") != NULL);
    loss_text(&c, ACT_MERGE, &layout.parts[1], text, sizeof text);
    CHECK(strstr(text, "sata1p2 (200 MiB, FAT32) will be deleted") != NULL);
    CHECK(strstr(text, "sata1p1 grows into its space and keeps its files") != NULL);
    loss_text(&c, ACT_NEW_TABLE, NULL, text, sizeof text);
    CHECK_STR(text, "Everything on sata1 (1 GiB) will be erased: all 2 partitions and their "
                    "files.");

    /* Typing: not for an ordinary partition; its name for a protected
     * one; the disk's name for a new table over partitions. */
    CHECK(typed_confirmation(&c, ACT_DELETE, NULL) == NULL);
    layout.parts[0].flags |= DPART_PROTECTED;
    CHECK_STR(typed_confirmation(&c, ACT_DELETE, NULL), "sata1p1");
    CHECK_STR(typed_confirmation(&c, ACT_FORMAT, NULL), "sata1p1");
    CHECK(typed_confirmation(&c, ACT_CHECK, NULL) == NULL);
    CHECK_STR(typed_confirmation(&c, ACT_NEW_TABLE, NULL), "sata1");
    /* Merge: the protected one's name (the second one's first). */
    layout.parts[0].flags &= ~DPART_PROTECTED;
    layout.parts[1].flags |= DPART_PROTECTED;
    CHECK_STR(typed_confirmation(&c, ACT_MERGE, &layout.parts[1]), "sata1p2");
    /* Both protected: merge not offered at all. */
    layout.parts[0].flags |= DPART_PROTECTED;
    char why[160];
    CHECK(!action_allowed(&c, ACT_MERGE, why, sizeof why));
    /* An empty disk: a new table needs no typing, and loses nothing. */
    make_layout();
    layout.info.table = DISK_TABLE_NONE;
    layout.info.partition_count = 0;
    CHECK(typed_confirmation(&c, ACT_NEW_TABLE, NULL) == NULL);
    loss_text(&c, ACT_NEW_TABLE, NULL, text, sizeof text);
    CHECK(strstr(text, "nothing is lost") != NULL);
    CHECK(action_destroys(ACT_DELETE) && action_destroys(ACT_NEW_TABLE));
    CHECK(!action_destroys(ACT_CHECK) && !action_destroys(ACT_MOUNT));
}

/* ----------------------------------------------------- the system call -- */

static void test_syscall(void)
{
    struct disk_status st;
    CHECK_EQ(disk_status(&st), 0);
    CHECK_EQ(disk_list(NULL, 0) >= 0, 1);           /* just counting */
    struct disk_layout *l = malloc(sizeof *l);
    CHECK(l != NULL);
    if (l == NULL)
        return;
    CHECK_EQ(disk_layout("no-such-disk", l), -ENODEV);
    CHECK_EQ(disk_layout(NULL, l), -EFAULT);
    struct disk_job job;
    CHECK_EQ(disk_job(0xFFFFFFFFull, &job), -ENOENT);
    CHECK_EQ(disk_cancel(0xFFFFFFFFull) < 0, 1);
    CHECK_EQ(syscall3(SYS_DISK, 77, 0, 0), -EINVAL);   /* no such operation */
    /* Requests the kernel refuses before any job: malformed ones (for
     * root), anything at all (for everyone else). */
    struct account_entry me;
    bool root = identity(&me) == 0 && me.uid == 0;
    int want = root ? -EINVAL : -EPERM;
    struct disk_request r;
    memset(&r, 0, sizeof r);
    r.op = 99;
    strlcpy(r.disk, "sata1", sizeof r.disk);
    CHECK_EQ(disk_start(&r), want);
    CHECK(r.reply[0] != '\0');
    r.op = DISK_OP_CREATE;                          /* no size */
    CHECK_EQ(disk_start(&r), want);
    r.op = DISK_OP_DELETE;
    r.number = 1;
    memset(r.disk, 'x', sizeof r.disk);             /* not terminated */
    CHECK_EQ(disk_start(&r), want);
    if (!root) {
        /* A perfectly good request: still no, and the app's banner text. */
        memset(&r, 0, sizeof r);
        r.op = DISK_OP_NEW_TABLE;
        r.table = DISK_TABLE_GPT;
        strlcpy(r.disk, "sata0", sizeof r.disk);
        CHECK_EQ(disk_start(&r), -EPERM);
        CHECK_STR(r.reply, "Only root can change disks.");
        CHECK_EQ(disk_start_on(&r, 12345), -EPERM);     /* rights first */
        CHECK_EQ(disk_cancel(1), -EPERM);
    }
    CHECK_EQ(disk_start((struct disk_request *)8), -EFAULT);
    free(l);
}

/* Run a job to its end through SYS_DISK, as the app does: for that very
 * disk (its plug number: abi/disk.h, THAT VERY DISK). */
static int run(struct disk_request *r, struct disk_job *out)
{
    long plug = disk_plug(r->disk);
    long id = plug > 0 ? disk_start_on(r, (uint64_t)plug) : plug;
    if (id < 0) {
        printf("disks selftest: refused: %s\n", r->reply);
        return (int)id;
    }
    uint32_t last = 0;
    for (int i = 0; i < 6000; i++) {
        int err = disk_job((uint64_t)id, out);
        if (err < 0)
            return err;
        if (out->progress < last)               /* progress never goes back */
            return -EINVAL;
        last = out->progress;
        if (out->state >= DISK_JOB_DONE) {
            if (out->result < 0)
                printf("disks selftest: job said: %s\n", out->message);
            return out->result;
        }
        sleep_ms(10);
    }
    return -ETIMEDOUT;
}

/* Wait for the description to show the latest change. */
static void settle(void)
{
    disk_refresh();
    for (int i = 0; i < 300; i++) {
        struct disk_status st;
        if (disk_status(&st) == 0 && !st.refreshing)
            return;
        sleep_ms(10);
    }
}

static void test_session(const char *disk)
{
    static struct disk_layout l;
    struct disk_job job;
    struct disk_request r;

    memset(&r, 0, sizeof r);
    r.op = DISK_OP_NEW_TABLE;
    r.table = DISK_TABLE_GPT;
    strlcpy(r.disk, disk, sizeof r.disk);
    strlcpy(r.confirm, disk, sizeof r.confirm);
    /* Review r3, finding 16: a job for another disk's plug number (the
     * one asked about was swapped for this one) is refused, nothing done. */
    long plug = disk_plug(disk);
    CHECK(plug > 0);
    CHECK_EQ(disk_plug("no-such-disk"), -ENODEV);
    CHECK_EQ(disk_plug(disk), plug);
    CHECK_EQ(disk_start_on(&r, (uint64_t)plug + 1000), -ESTALE);
    CHECK(strstr(r.reply, "not plugged in any more") != NULL);
    CHECK_EQ(run(&r, &job), 0);
    CHECK_EQ(job.state, DISK_JOB_DONE);
    CHECK_EQ(job.progress, 1000);
    settle();
    CHECK_EQ(disk_layout(disk, &l), 0);
    CHECK_EQ(l.info.table, DISK_TABLE_GPT);
    CHECK_EQ(l.info.gap_count, 1);

    /* Create + format + mount the first 300 MiB. */
    memset(&r, 0, sizeof r);
    r.op = DISK_OP_CREATE;
    strlcpy(r.disk, disk, sizeof r.disk);
    r.start = l.gaps[0].start;
    r.sectors = 300 * MIB_SECTORS;
    r.flags = DISK_REQ_FORMAT | DISK_REQ_MOUNT;
    strlcpy(r.label, "SELFTEST", sizeof r.label);
    memcpy(r.type_guid, type_choices_gpt[0].guid, 16);
    CHECK_EQ(run(&r, &job), 0);
    CHECK(job.mount[0] == '/');
    char path[80];
    snprintf(path, sizeof path, "%s/hello.txt", job.mount);
    int fd = file_open(path, FILE_WRITE | FILE_CREATE);
    CHECK(fd >= 0);
    if (fd >= 0) {
        CHECK_EQ(file_write(fd, "hello\n", 6), 6);
        handle_close(fd);
    }
    settle();
    CHECK_EQ(disk_layout(disk, &l), 0);
    CHECK_EQ(l.info.partition_count, 1);
    const struct disk_part *p = &l.parts[0];
    CHECK_STR(p->label, "SELFTEST");
    CHECK_EQ(p->fs, DISK_FS_FAT32);
    CHECK(p->flags & DPART_MOUNTED);
    CHECK_STR(p->mount, job.mount);

    /* The app's rules agree: deleting it is possible (unmounting first). */
    struct item items[ITEM_MAX];
    layout_items(&l, false, items, ITEM_MAX);
    struct context c = { &l, &items[0], true, false };
    char why[160];
    CHECK(action_allowed(&c, ACT_DELETE, why, sizeof why));
    CHECK(action_allowed(&c, ACT_RESIZE, why, sizeof why));

    /* Grow to 500 MiB, unmounting it first; the file survives. */
    memset(&r, 0, sizeof r);
    r.op = DISK_OP_RESIZE;
    strlcpy(r.disk, disk, sizeof r.disk);
    r.number = p->number;
    r.expect_start = p->start;
    r.expect_sectors = p->sectors;
    r.sectors = 500 * MIB_SECTORS;
    r.flags = DISK_REQ_UNMOUNT_FIRST;
    CHECK_EQ(run(&r, &job), 0);
    /* A request made from the old view is now refused as stale. */
    CHECK_EQ(run(&r, &job), -ESTALE);
    memset(&r, 0, sizeof r);
    r.op = DISK_OP_MOUNT;
    strlcpy(r.disk, disk, sizeof r.disk);
    r.number = 1;
    CHECK_EQ(run(&r, &job), 0);
    snprintf(path, sizeof path, "%s/hello.txt", job.mount);
    char buffer[16] = "";
    fd = file_open(path, FILE_READ);
    CHECK(fd >= 0);
    if (fd >= 0) {
        CHECK_EQ(file_read(fd, buffer, sizeof buffer), 6);
        handle_close(fd);
    }
    CHECK_EQ(memcmp(buffer, "hello\n", 6), 0);

    /* Check (mounted: in place), then delete (unmounted first). */
    r.op = DISK_OP_CHECK;
    CHECK_EQ(run(&r, &job), 0);
    CHECK(strstr(job.message, "No problems") != NULL);
    settle();
    CHECK_EQ(disk_layout(disk, &l), 0);
    memset(&r, 0, sizeof r);
    r.op = DISK_OP_DELETE;
    strlcpy(r.disk, disk, sizeof r.disk);
    r.number = 1;
    r.expect_start = l.parts[0].start;
    r.expect_sectors = l.parts[0].sectors;
    CHECK_EQ(l.parts[0].sectors, 500 * MIB_SECTORS);
    CHECK_EQ(run(&r, &job), -EBUSY);                /* mounted, not asked */
    r.flags = DISK_REQ_UNMOUNT_FIRST;
    CHECK_EQ(run(&r, &job), 0);
    settle();
    CHECK_EQ(disk_layout(disk, &l), 0);
    CHECK_EQ(l.info.partition_count, 0);
}

/* ext4: grow and merge (as `disk resize/merge/grow`), never shrink. */
static void test_ext4(void)
{
    make_layout();
    struct item items[ITEM_MAX];
    layout_items(&layout, false, items, ITEM_MAX);
    char why[160], text[400];
    struct context c = { &layout, &items[0], true, false };
    struct disk_part *p = &layout.parts[0];
    p->fs = DISK_FS_EXT4;
    p->fs_max_sectors = 1000 * MIB_SECTORS;
    p->fs_bytes = (uint64_t)p->sectors * DISK_SECTOR;
    CHECK(can(&c, ACT_RESIZE, why));
    CHECK(can(&c, ACT_MERGE, why));
    CHECK(!can(&c, ACT_CHECK, why));
    /* Only grows: a MiB more than now at least. */
    CHECK_EQ(resize_min_sectors(p), p->sectors + MIB_SECTORS);
    CHECK(!ext4_smaller_than_partition(p));
    loss_text(&c, ACT_RESIZE, NULL, text, sizeof text);
    CHECK(strstr(text, "only grow") != NULL && strstr(text, "never shrinks") != NULL);
    /* FAT32 may shrink. */
    p->fs = DISK_FS_FAT32;
    CHECK_EQ(resize_min_sectors(p), FAT32_MIN_SECTORS);
    p->fs = DISK_FS_EXT4;
    /* Nothing free after it: no resize (it would have to shrink). */
    layout.gaps[0].sectors = 0;
    layout.gaps[0].start = 0;
    CHECK(!can(&c, ACT_RESIZE, why));
    CHECK_STR(why, "ext4 only grows, and no free space follows it");
    /* ...unless its volume is smaller than the partition (unmounted). */
    p->fs_bytes = 100ull << 20;
    CHECK(ext4_smaller_than_partition(p));
    CHECK(can(&c, ACT_RESIZE, why));
    CHECK_EQ(resize_min_sectors(p), p->sectors);
    p->flags |= DPART_MOUNTED;              /* mounted: statfs's size, not known */
    CHECK(!ext4_smaller_than_partition(p));
    make_layout();
    layout_items(&layout, false, items, ITEM_MAX);
    p->fs = DISK_FS_EXT4;
    /* At its largest already. */
    p->fs_max_sectors = p->sectors;
    CHECK(!can(&c, ACT_RESIZE, why));
    CHECK_STR(why, "This ext4 volume can't grow any further");
    /* Merge beyond what it can grow to. */
    p->fs_max_sectors = 400 * MIB_SECTORS;
    CHECK(!can(&c, ACT_MERGE, why));
    CHECK(strstr(why, "Its ext4 can only grow to 400 MiB") != NULL);
    /* NTFS stays as it is. */
    p->fs = DISK_FS_NTFS;
    CHECK(!can(&c, ACT_MERGE, why));
    CHECK_STR(why, "Only into a FAT32 or ext4 volume");
    make_layout();
}

/* --------------------------------------------------- reference pictures -- */

/* The window drawn headless for fixed disks (golden.h; PLAN.md TK1): the
 * look kui must keep when Disks moves to it (TK4). A changed hash is
 * printed with the new number; the picture is looked at (--golden-out)
 * before the number here is changed. */
#define GOLDEN_DISKS_EMPTY      0x44dc03eb69b7456cull
#define GOLDEN_DISKS_LAYOUT     0x8e488a0493ec336dull
#define GOLDEN_DISKS_LAYOUT_LIGHT 0x8602a1f33a2154abull
#define GOLDEN_DISKS_LAYOUT_150   0x0ccc98b2af201430ull
/* TK9: High contrast black; the partitions keep their colours (a share's
 * colour is its legend), the tool bar's Delete its danger colour */
#define GOLDEN_DISKS_LAYOUT_CONTRAST 0x9e0ddb6af210ba4aull

/* The person's choices the pictures are drawn with (K481); NULL: the
 * defaults. The window is 980 x 640 points at their scale. */
static const struct kui_choices *shown_choices;

static void picture(const char *name, const struct disk_info *disks, size_t count,
                    const struct disk_layout *l, int item, uint64_t expected)
{
    struct gfx_surface s;
    checks++;
    uint32_t scale = shown_choices != NULL ? shown_choices->scale : 100;
    if (gfx_surface_alloc(&s, (int32_t)(980 * scale / 100), (int32_t)(640 * scale / 100)) < 0) {
        printf("FAIL picture %s: no memory\n", name);
        failures++;
        return;
    }
    if (disks_picture(&s, disks, count, l, item, shown_choices) != 0) {
        printf("FAIL picture %s: not drawn\n", name);
        failures++;
    } else if (golden_check("disks", name, &s, expected) < 0) {
        failures++;
    }
    gfx_surface_free(&s);
}

static void test_pictures(void)
{
    picture("empty", NULL, 0, NULL, -1, GOLDEN_DISKS_EMPTY);
    make_layout();
    static struct disk_info disks[2];
    disks[0] = layout.info;
    memset(&disks[1], 0, sizeof disks[1]);
    strlcpy(disks[1].name, "usb1", sizeof disks[1].name);
    strlcpy(disks[1].model, "Stick", sizeof disks[1].model);
    disks[1].sectors = 16384ull * MIB_SECTORS;
    disks[1].bus = DISK_BUS_USB;
    disks[1].table = DISK_TABLE_MBR;
    picture("layout", disks, 2, &layout, 0, GOLDEN_DISKS_LAYOUT);
    struct kui_choices light = *kui_get_choices(NULL);
    light.dark = false;
    shown_choices = &light;
    picture("layout-light", disks, 2, &layout, 0, GOLDEN_DISKS_LAYOUT_LIGHT);
    struct kui_choices big = *kui_get_choices(NULL);
    big.scale = 150;
    shown_choices = &big;
    picture("layout-150", disks, 2, &layout, 0, GOLDEN_DISKS_LAYOUT_150);
    struct kui_choices contrast = *kui_get_choices(NULL);
    contrast.high_contrast = true;
    shown_choices = &contrast;
    picture("layout-contrast", disks, 2, &layout, 0, GOLDEN_DISKS_LAYOUT_CONTRAST);
    shown_choices = NULL;
}

/* ------------------------------------------------------------ the window -- */

/* The window as Disks runs it, without a screen (kui_app_*): the table's
 * keys, the map, the tool bar (an allowed button opens its dialog, a
 * refused one does nothing), the commands (Del, F2, Ctrl+N), a dialog
 * with a name to type, the menu by keyboard and by right-click, Esc and
 * the close button. The disks are made up with names no disk has, so
 * every request that reaches the kernel is refused there (-ENODEV as
 * root, -EPERM as a user) and nothing is touched. Each step is painted. */
static struct gfx_surface win;
static uint64_t win_time = 1000;

static void win_step(kui_app *a)
{
    struct kui_event none = { .size = sizeof none };
    kui_app_tick(a, win_time);          /* what was posted (MSG_START, MSG_JOB) */
    kui_app_event(a, &none);            /* the messages, to update */
    kui_app_frame(a, 980, 640);
    kui_paint(kui_app_ui(a), &win, true);
}

static void win_key(kui_app *a, uint32_t key, uint32_t mods)
{
    struct kui_event e = { .size = sizeof e, .kind = KUI_EV_KEY_DOWN, .key = key,
                           .modifiers = mods };
    kui_app_event(a, &e);
    win_step(a);
}

static void win_text(kui_app *a, const char *text, uint32_t length)
{
    struct kui_event e = { .size = sizeof e, .kind = KUI_EV_TEXT, .text = text,
                           .text_len = length };
    kui_app_event(a, &e);
    win_step(a);
}

static void win_click(kui_app *a, int32_t x, int32_t y, uint32_t button)
{
    static const uint32_t kinds[] = { KUI_EV_POINTER_MOVE, KUI_EV_POINTER_DOWN,
                                      KUI_EV_POINTER_UP };
    for (size_t i = 0; i < 3; i++) {
        win_time += 400;                /* never a double-click */
        struct kui_event e = { .size = sizeof e, .kind = kinds[i], .x = x, .y = y,
                               .button = button, .time_ms = win_time };
        kui_app_event(a, &e);
        win_step(a);
    }
}

/* A request the kernel took: its job runs (and fails: no such disk);
 * followed as the job timer would, until it ends (at most 3 s). The end
 * reads the real disks again (as it should), so the made-up ones are put
 * back from `keep` before anything else is pressed: no step of this test
 * may reach a real disk. */
static struct disks_app keep;

static void win_job(kui_app *a)
{
    for (int i = 0; i < 300 && app.job_active; i++) {
        sleep_ms(10);
        if (kui_post(a, MSG_JOB, 0) != 0)
            break;
        win_step(a);
    }
}

static void win_restore(kui_app *a)
{
    uint32_t dialogs = app.dlg.generation, menus = app.menu_generation;
    uint64_t version = app.version;
    app = keep;
    app.dlg.generation = dialogs;
    app.menu_generation = menus;
    app.version = version + 1;
    win_step(a);
}

static kui_id id_in(const char *const *path, size_t count, const char *key, int n)
{
    kui_id id = disks_id(path, count);
    return kui_child_id(id, n < 0 ? kui_key(key) : kui_key_n(key, (uint64_t)n));
}

static const char *const rows_path[] = { "disks", "body", "main", "table", "rows" };
static const char *const map_path[] = { "disks", "body", "main", "maprow", "map" };
static const char *const tools_path[] = { "disks", "toolbar", "tools" };
static const char *const side_path[] = { "disks", "body", "side", "in", "list" };

/* The dialog's elements: a layer, so a child of the root. */
static kui_id dialog_part(const char *a, int n, const char *b)
{
    kui_id id = kui_child_id(kui_child_id(kui_child_id(0, kui_key("kui-root")),
                                          kui_key_n("dialog", app.dlg.generation)),
                             kui_key("content"));
    id = kui_child_id(id, n < 0 ? kui_key(a) : kui_key_n(a, (uint64_t)n));
    return b != NULL ? kui_child_id(id, kui_key(b)) : id;
}

static int act(kui_app *a, kui_id id, int what)
{
    int r = kui_act(kui_app_ui(a), id, what, KUI_SOURCE_PERSON, 0);
    win_step(a);
    return r;
}

static void click_on(kui_app *a, kui_id id, uint32_t button)
{
    struct gfx_rect r = { 0 };
    CHECK(kui_rect_of(kui_app_ui(a), id, &r) && r.w > 0 && r.h > 0);
    win_click(a, r.x + r.w / 2, r.y + r.h / 2, button);
}

static void test_window(void)
{
    make_layout();
    static struct disk_layout l;
    static struct disk_info disks[2];
    l = layout;
    strlcpy(l.info.name, "nodisk0", sizeof l.info.name);
    strlcpy(l.parts[0].device, "nodisk0p1", sizeof l.parts[0].device);
    strlcpy(l.parts[1].device, "nodisk0p2", sizeof l.parts[1].device);
    disks[0] = l.info;
    memset(&disks[1], 0, sizeof disks[1]);
    strlcpy(disks[1].name, "nodisk1", sizeof disks[1].name);
    disks[1].sectors = 16384ull * MIB_SECTORS;
    disks[1].bus = DISK_BUS_USB;
    CHECK_EQ(disks_fill(disks, 2, &l, 0), 0);

    struct kui_app_def def = { .size = sizeof def, .state = &app, .view = disks_view,
                               .update = disks_update, .setup = disks_picture_setup,
                               .keys_msg = MSG_KEYS, .close_msg = MSG_CLOSE };
    kui_app *a = NULL;
    CHECK(gfx_surface_alloc(&win, 980, 640) == 0);
    CHECK_EQ(kui_app_create(&def, &a), 0);
    if (a == NULL || win.pixels == NULL) {
        if (a != NULL)
            kui_app_destroy(a);
        if (win.pixels != NULL)
            gfx_surface_free(&win);
        disks_fill(NULL, 0, NULL, -1);
        return;
    }
    kui_ui *ui = kui_app_ui(a);
    win_step(a);
    /* opening: the disk list has the keys */
    CHECK_EQ(kui_post(a, MSG_START, 0), 0);
    win_step(a);
    CHECK_EQ(kui_focused(ui), disks_id(side_path, 5));

    /* the table: arrows, End, Home move the selection */
    CHECK_EQ(act(a, disks_id(rows_path, 5), KUI_ACT_FOCUS), 0);
    win_key(a, KUI_KEY_DOWN, 0);
    CHECK_EQ(app.item, 1);
    win_key(a, KUI_KEY_END, 0);
    CHECK_EQ(app.item, 3);
    win_key(a, KUI_KEY_HOME, 0);
    CHECK_EQ(app.item, 0);

    /* the map: a click on the second partition's share selects its row */
    click_on(a, id_in(map_path, 5, "share", 2), 1);
    CHECK_EQ(app.item, 2);

    /* the tool bar: Create is refused on a partition, allowed on free
     * space, where it opens its dialog; Cancel closes it */
    CHECK(act(a, id_in(tools_path, 3, "tool", ACT_CREATE), KUI_ACT_PRESS) != 0);
    CHECK_EQ(app.dlg.kind, DLG_NONE);
    click_on(a, id_in(rows_path, 5, "row", 1), 1);
    CHECK_EQ(app.item, 1);
    CHECK_EQ(act(a, id_in(tools_path, 3, "tool", ACT_CREATE), KUI_ACT_PRESS), 0);
    CHECK_EQ(app.dlg.kind, DLG_CREATE);
    CHECK_EQ(act(a, dialog_part("buttons", -1, "cancel"), KUI_ACT_PRESS), 0);
    CHECK_EQ(app.dlg.kind, DLG_NONE);
    /* Ctrl+N: the same; Esc closes it */
    win_key(a, 'n', KUI_MOD_CTRL);
    CHECK_EQ(app.dlg.kind, DLG_CREATE);
    win_key(a, KUI_KEY_ESCAPE, 0);
    CHECK_EQ(app.dlg.kind, DLG_NONE);

    /* F2 on PHOTOS: its properties; the first field has the keys, and
     * anything but plain ASCII is refused with a word */
    click_on(a, id_in(rows_path, 5, "row", 0), 1);
    win_key(a, KUI_KEY_F2, 0);
    CHECK_EQ(app.dlg.kind, DLG_EDIT);
    CHECK(app.dlg.field_count > 0);
    CHECK_EQ(kui_focused(ui), dialog_part("field", 0, "box"));
    win_text(a, "\xc3\xa9", 2);
    CHECK(app.dlg.error[0] != '\0');
    win_key(a, KUI_KEY_ESCAPE, 0);
    CHECK_EQ(app.dlg.kind, DLG_NONE);

    /* Del: the dialog; a name to type holds OK back until it is typed;
     * then OK sends it, the kernel refuses (no such disk), and the
     * refusal is shown */
    win_key(a, KUI_KEY_DELETE, 0);
    CHECK_EQ(app.dlg.kind, DLG_CONFIRM);
    CHECK_EQ(app.dlg.action, ACT_DELETE);
    {   /* where the old dialog had it: the body 56 below the top, the
         * buttons 24 above the bottom */
        kui_id box_id = kui_child_id(kui_child_id(0, kui_key("kui-root")),
                                     kui_key_n("dialog", app.dlg.generation));
        struct gfx_rect box = { 0 }, body = { 0 }, ok = { 0 };
        CHECK(kui_rect_of(ui, box_id, &box));
        CHECK(kui_rect_of(ui, dialog_part("body", -1, NULL), &body));
        CHECK(kui_rect_of(ui, dialog_part("buttons", -1, "ok"), &ok));
        CHECK_EQ(body.y - box.y, 56);
        CHECK_EQ(body.x - box.x, 24);
        CHECK_EQ(box.y + box.h - (ok.y + ok.h), 24);
    }
    if (app.dlg.typed != NULL) {
        int f = app.dlg.field_count - 1;
        CHECK(f >= 0 && app.dlg.fields[f].typed_name);
        CHECK(act(a, dialog_part("buttons", -1, "ok"), KUI_ACT_PRESS) != 0);
        CHECK_EQ(app.dlg.kind, DLG_CONFIRM);
        CHECK_EQ(act(a, dialog_part("field", f, "box"), KUI_ACT_FOCUS), 0);
        win_text(a, app.dlg.typed, (uint32_t)strlen(app.dlg.typed));
        CHECK_STR(app.dlg.fields[f >= 0 ? f : 0].text, app.dlg.typed);
    }
    keep = app;
    keep.dlg.kind = DLG_NONE;
    CHECK_EQ(act(a, dialog_part("buttons", -1, "ok"), KUI_ACT_PRESS), 0);
    CHECK_EQ(app.dlg.kind, DLG_NONE);
    win_job(a);
    CHECK(app.message[0] != '\0' && app.message_error);
    CHECK(!app.job_active);
    win_restore(a);
    CHECK_STR(app.disk_name, "nodisk0");
    app.message_error = true;           /* an error stays until Esc */
    snprintf(app.message, sizeof app.message, "A refusal.");
    win_step(a);
    /* Esc: the message goes */
    CHECK_EQ(act(a, disks_id(rows_path, 5), KUI_ACT_FOCUS), 0);
    win_key(a, KUI_KEY_ESCAPE, 0);
    CHECK_STR(app.message, "");

    /* the menu: Shift+F10 opens it under the row, Esc closes it */
    win_key(a, KUI_KEY_F10, KUI_MOD_SHIFT);
    CHECK(app.menu_open);
    win_key(a, KUI_KEY_ESCAPE, 0);
    CHECK(!app.menu_open);
    /* a right-click on the second partition's row: selected, its menu; Check from it
     * goes to the kernel and is refused */
    click_on(a, id_in(rows_path, 5, "row", 2), 3);
    CHECK_EQ(app.item, 2);
    CHECK(app.menu_open);
    kui_id item = kui_child_id(kui_child_id(kui_child_id(0, kui_key("kui-root")),
                                            kui_key_n("menu", app.menu_generation)),
                               kui_key_n("item", ACT_CHECK));
    keep = app;
    keep.menu_open = false;
    CHECK_EQ(act(a, item, KUI_ACT_PRESS), 0);
    CHECK(!app.menu_open);
    win_job(a);
    CHECK(app.message_error && !app.job_active);
    win_restore(a);
    CHECK_STR(app.disk_name, "nodisk0");

    /* Nothing new, nothing drawn (audit 17, D3): ten messages that change
     * nothing (as an idle poll) leave the painters' version alone; a new
     * selection raises it. */
    {
        /* the test itself changed the state behind update's back (the
         * made-up disks put back): the first message draws that */
        CHECK_EQ(kui_post(a, MSG_MESSAGE_GONE, 12345), 0);
        win_step(a);
        uint64_t before = app.version;
        for (int i = 0; i < 10; i++) {
            CHECK_EQ(kui_post(a, MSG_MESSAGE_GONE, 12345), 0);
            win_step(a);
        }
        CHECK_EQ(app.version, before);
        int row = app.item == 0 ? 2 : 0;
        click_on(a, id_in(rows_path, 5, "row", row), 1);
        CHECK_EQ(app.item, row);
        CHECK(app.version != before);
    }

    /* A stick swapped under an open dialog (audit 17, D1): New partition
     * table opened on nodisk0 and its name typed; then another disk has
     * the name (load_layout reads another plug number). The poll closes
     * the dialog and says why; nothing is started. */
    for (int pass = 0; pass < 2; pass++) {
        app.message[0] = '\0';
        app.message_error = false;
        CHECK_EQ(kui_post(a, MSG_ACTION, ACT_NEW_TABLE), 0);
        win_step(a);
        CHECK_EQ(app.dlg.kind, DLG_NEW_TABLE);
        CHECK(app.dlg.plug == DISKS_FILL_PLUG);
        if (app.dlg.typed != NULL) {
            int f = app.dlg.field_count - 1;
            CHECK(f >= 0 && app.dlg.fields[f].typed_name);
            CHECK_EQ(act(a, dialog_part("field", f, "box"), KUI_ACT_FOCUS), 0);
            win_text(a, app.dlg.typed, (uint32_t)strlen(app.dlg.typed));
        }
        app.layout_plug = DISKS_FILL_PLUG + 1;  /* another stick, same name */
        if (pass == 0) {
            disks_layout_loaded();              /* as the poll's read ends */
            win_step(a);
        } else {                                /* OK before the poll saw it */
            CHECK_EQ(act(a, dialog_part("buttons", -1, "ok"), KUI_ACT_PRESS), 0);
        }
        CHECK_EQ(app.dlg.kind, DLG_NONE);
        CHECK(!app.job_active);
        CHECK(app.message_error &&
              strstr(app.message, "changed while the dialog was open") != NULL);
        app.layout_plug = DISKS_FILL_PLUG;
        app.message[0] = '\0';
        win_step(a);
    }

    /* Audit 17 review L-4 (K1696): a read of the layout that fails while
     * the disk keeps its plug is not "the disk changed". The dialog stays,
     * says it couldn't read the layout, and OK waits; a later read that
     * works clears the words. */
    {
        app.message[0] = '\0';
        app.message_error = false;
        CHECK_EQ(kui_post(a, MSG_ACTION, ACT_NEW_TABLE), 0);
        win_step(a);
        CHECK_EQ(app.dlg.kind, DLG_NEW_TABLE);
        if (app.dlg.typed != NULL) {
            int f = app.dlg.field_count - 1;
            CHECK_EQ(act(a, dialog_part("field", f, "box"), KUI_ACT_FOCUS), 0);
            win_text(a, app.dlg.typed, (uint32_t)strlen(app.dlg.typed));
        }
        app.have_layout = false;                /* read_layout's failure */
        app.layout_plug = 0;
        app.read_plug = DISKS_FILL_PLUG;        /* ... on the same disk */
        app.read_error = -EIO;
        disks_layout_loaded();
        win_step(a);
        CHECK_EQ(app.dlg.kind, DLG_NEW_TABLE);
        CHECK(strstr(app.dlg.error, "Couldn't read the disk's layout again") != NULL);
        CHECK(strstr(app.message, "changed while the dialog was open") == NULL);
        CHECK_EQ(act(a, dialog_part("buttons", -1, "ok"), KUI_ACT_PRESS), 0);
        win_step(a);
        CHECK_EQ(app.dlg.kind, DLG_NEW_TABLE);  /* OK waits */
        CHECK(!app.job_active);
        app.have_layout = true;                 /* read again */
        app.layout_plug = DISKS_FILL_PLUG;
        app.read_error = 0;
        disks_layout_loaded();
        CHECK_EQ(app.dlg.kind, DLG_NEW_TABLE);
        CHECK(app.dlg.error[0] == '\0');
        /* The same failure with another plug is a changed disk. */
        app.have_layout = false;
        app.layout_plug = 0;
        app.read_plug = DISKS_FILL_PLUG + 1;
        app.read_error = -EIO;
        disks_layout_loaded();
        CHECK_EQ(app.dlg.kind, DLG_NONE);
        CHECK(strstr(app.message, "changed while the dialog was open") != NULL);
        app.have_layout = true;
        app.layout_plug = DISKS_FILL_PLUG;
        app.read_plug = 0;
        app.read_error = 0;
        app.message[0] = '\0';
        win_step(a);
    }

    /* The person's alone (audit 17, D4): an agent can't press a dialog's
     * OK, type the confirming name or start an action that erases data -
     * kui refuses it by the element's person-only mark, and a message that
     * reaches update anyway is refused there too. */
    {
        CHECK_EQ(kui_post(a, MSG_ACTION, ACT_NEW_TABLE), 0);
        win_step(a);
        CHECK_EQ(app.dlg.kind, DLG_NEW_TABLE);
        int f = app.dlg.field_count - 1;
        CHECK(f >= 0 && app.dlg.fields[f >= 0 ? f : 0].typed_name);
        CHECK(kui_act_text(ui, dialog_part("field", f, "box"), "nodisk0", 7,
                           KUI_SOURCE_AGENT, 7) != 0);
        CHECK(strstr(kui_refusal(ui), "person only") != NULL);
        CHECK_EQ(act(a, dialog_part("field", f, "box"), KUI_ACT_FOCUS), 0);
        win_text(a, app.dlg.typed, (uint32_t)strlen(app.dlg.typed));
        CHECK(kui_act(ui, dialog_part("buttons", -1, "ok"), KUI_ACT_PRESS,
                      KUI_SOURCE_AGENT, 7) != 0);
        CHECK(strstr(kui_refusal(ui), "person only") != NULL);
        win_step(a);
        CHECK_EQ(app.dlg.kind, DLG_NEW_TABLE);
        app.message[0] = '\0';
        struct kui_msg m = { .size = sizeof m, .msg = MSG_DLG_OK, .source = KUI_SOURCE_AGENT };
        disks_update(a, &app, &m, NULL);
        CHECK_EQ(app.dlg.kind, DLG_NEW_TABLE);
        CHECK(!app.job_active);
        CHECK(strstr(app.message, "An agent can't") != NULL);
        CHECK_EQ(act(a, dialog_part("buttons", -1, "cancel"), KUI_ACT_PRESS), 0);
        CHECK_EQ(app.dlg.kind, DLG_NONE);
        m.msg = MSG_ACTION;
        m.value = ACT_DELETE;
        disks_update(a, &app, &m, NULL);
        CHECK_EQ(app.dlg.kind, DLG_NONE);
        app.message[0] = '\0';
        win_step(a);
    }

    /* another disk from the list */
    click_on(a, id_in(side_path, 5, "disk", 1), 1);
    CHECK_EQ(app.disk, 1);
    CHECK_STR(app.disk_name, "nodisk1");

    /* the window's close button: Disks quits */
    kui_app_close(a);
    int code = -1;
    CHECK(kui_app_done(a, &code) && code == 0);
    kui_app_destroy(a);
    gfx_surface_free(&win);
    disks_fill(NULL, 0, NULL, -1);      /* no app left behind */
}

int selftest_run(const char *disk)
{
    test_words();
    test_items();
    test_rules();
    test_confirmations();
    test_ext4();
    test_syscall();
    test_pictures();
    test_window();
    if (disk != NULL)
        test_session(disk);
    printf("disks selftest: %d of %d checks passed%s\n", checks - failures, checks,
           disk != NULL ? " (with a disk session)" : "");
    return failures;
}
