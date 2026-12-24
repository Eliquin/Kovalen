/*
 * msc_reattach_test.c - a USB disk that goes away for a moment and comes
 * back (K710; drivers/usb/msc.c, "WHEN THE DISK GOES AWAY FOR A MOMENT").
 *
 * The disks here are pretend drives: a SCSI transport (struct
 * msc_transport) answering from a RAM disk, run by msc_run on a thread of
 * its own as xhci.c runs a real one. A controller reset is what xhci.c
 * does to a disk's transport: its commands fail with -ENODEV at once (the
 * controller died, `dead`), and a moment later the transport is reported
 * gone (`gone`; device_forget_keeping_pages). The device that "comes
 * back" is a new transport, on the same RAM disk (the same stick) or on
 * another one (a different stick put in).
 *
 * What is checked:
 *   - the same disk comes back: the existing block device carries on with
 *     the new transport - its FAT volume and the encrypted volume with
 *     ext4 above it stay mounted, open files are written and read across
 *     the drop, the writes that met the dead controller and those issued
 *     during the gap wait and then reach the disk through the NEW
 *     transport (and what they wrote is there when read back cold);
 *   - a different disk with the same USB ids and serial number (its
 *     partition table changed, or one block the cache holds) is refused:
 *     it becomes a new disk and nothing is written to it; the right disk
 *     can still come back after;
 *   - a disk that never comes back is lost after the time-out, as before
 *     K710 (its waiting writes fail, it is unregistered); a disk with
 *     another serial number meanwhile is simply a new disk;
 *   - the USB string descriptor parser the serial numbers come from.
 */
#include "test/ktest.h"
#include "drivers/usb/msc.h"
#include "drivers/usb/xhci.h"
#include "block/block.h"
#include "block/ptable.h"
#include "block/crypt.h"
#include "fs/vfs.h"
#include "fs/fat.h"
#include "fs/ext4.h"
#include "fs/storage.h"
#include "session/vault.h"
#include "abi/file.h"
#include "abi/disk.h"
#include "sched/thread.h"
#include "drivers/timer.h"
#include "mm/kheap.h"
#include "mm/memory.h"
#include "lib/string.h"
#include "lib/errno.h"
#include "lib/format.h"

#define MIB_SECTORS     2048u
#define FAT_DIR         "/tmp/ktreat_fat"
#define EXT_DIR         "/tmp/ktreat_ext"
#define WAIT_MS         8000

/* ------------------------------------------------- the pretend drive -- */

struct fake {
    struct msc_transport t;
    struct block_device *backing;       /* a RAM disk, never registered   */
    volatile bool dead;                 /* the controller died: -ENODEV   */
    volatile bool gone;                 /* ... and the device is forgotten */
    volatile bool done;                 /* msc_run returned               */
    uint64_t writes;                    /* WRITE commands that reached it */
};

static void put_be32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v >> 24); p[1] = (uint8_t)(v >> 16); p[2] = (uint8_t)(v >> 8); p[3] = (uint8_t)v;
}

static uint32_t get_be32(const uint8_t *p)
{
    return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3];
}

static uint32_t reply(void *data, uint32_t length, const void *bytes, uint32_t size)
{
    uint32_t n = size < length ? size : length;
    memcpy(data, bytes, n);
    return n;
}

static int fake_command(void *context, const uint8_t *cdb, uint8_t cdb_length, bool in,
                        void *data, uint32_t length, uint32_t *actual)
{
    (void)cdb_length;
    struct fake *f = context;
    struct block_device *b = f->backing;
    *actual = 0;
    if (f->dead || f->gone)
        return -ENODEV;
    switch (cdb[0]) {
    case 0x00:                          /* TEST UNIT READY */
    case 0x1B:                          /* START STOP UNIT */
    case 0x35:                          /* SYNCHRONIZE CACHE */
        return 0;
    case 0x03: {                        /* REQUEST SENSE: nothing to say */
        uint8_t sense[18] = { 0x70, 0, 0, 0, 0, 0, 0, 10 };
        *actual = reply(data, length, sense, sizeof sense);
        return 0;
    }
    case 0x12: {                        /* INQUIRY: a disk */
        uint8_t q[36];
        memset(q, 0, sizeof q);
        q[2] = 6;
        q[4] = 31;
        memcpy(q + 8, "KOVTEST ", 8);
        memcpy(q + 16, "REATTACH DISK   ", 16);
        *actual = reply(data, length, q, sizeof q);
        return 0;
    }
    case 0x1A: {                        /* MODE SENSE (6): not protected */
        uint8_t m[4] = { 3, 0, 0, 0 };
        *actual = reply(data, length, m, sizeof m);
        return 0;
    }
    case 0x25: {                        /* READ CAPACITY (10) */
        uint8_t c[8];
        put_be32(c, (uint32_t)(b->sectors - 1));
        put_be32(c + 4, SECTOR_SIZE);
        *actual = reply(data, length, c, sizeof c);
        return 0;
    }
    case 0x28:                          /* READ (10) */
    case 0x2A: {                        /* WRITE (10) */
        uint64_t lba = get_be32(cdb + 2);
        uint32_t n = (uint32_t)cdb[7] << 8 | cdb[8];
        if (lba + n > b->sectors || (uint64_t)n * SECTOR_SIZE != length ||
            in != (cdb[0] == 0x28))
            return 1;
        int err = in ? b->ops->read(b, lba, n, data) : b->ops->write(b, lba, n, data);
        if (err != 0)
            return -EIO;
        if (!in)
            __atomic_add_fetch(&f->writes, 1, __ATOMIC_RELAXED);
        *actual = length;
        return 0;
    }
    default:
        return 1;
    }
}

static int fake_thread(void *argument)
{
    struct fake *f = argument;
    msc_run(&f->t);
    __atomic_store_n(&f->done, true, __ATOMIC_RELEASE);
    return 0;
}

/* A drive on `backing` with `serial`, plugged in (its thread started).
 * NULL without memory. Freed only once `done` (fake_free). */
static struct fake *fake_plug(struct block_device *backing, const char *serial)
{
    struct fake *f = kzalloc(sizeof *f);
    if (f == NULL)
        return NULL;
    f->backing = backing;
    f->t.command = fake_command;
    f->t.context = f;
    f->t.max_transfer = 64 * 1024;
    f->t.gone = &f->gone;
    f->t.vendor = 0x1234;
    f->t.product = 0x5678;
    f->t.no_automount = true;
    strlcpy(f->t.serial, serial, sizeof f->t.serial);
    struct thread *t = thread_create("kt-usb-disk", fake_thread, f);
    if (t == NULL) {
        kfree(f);
        return NULL;
    }
    thread_detach(t);
    return f;
}

/* The controller under it dies, then the device is reported gone. */
static void fake_reset(struct fake *f, uint32_t gap_ms)
{
    f->dead = true;
    if (gap_ms > 0)
        thread_sleep_ms(gap_ms);
    f->gone = true;
}

static bool wait_flag(volatile bool *flag, uint32_t ms)
{
    uint64_t deadline = timer_deadline_ms(ms);
    while (!__atomic_load_n(flag, __ATOMIC_ACQUIRE) && timer_ticks() < deadline)
        thread_sleep_ms(10);
    return __atomic_load_n(flag, __ATOMIC_ACQUIRE);
}

/* Unplug it for good and free it once its thread is done (else leave it:
 * a thread may still use it). Disks it holds must not be in use. */
static void fake_free(struct fake *f)
{
    if (f == NULL)
        return;
    f->gone = true;
    if (wait_flag(&f->done, 15000))
        kfree(f);
}

/* The disk reached through `f` now (a reference), waiting for it. */
static struct block_device *wait_device(struct fake *f, uint32_t ms)
{
    uint64_t deadline = timer_deadline_ms(ms);
    for (;;) {
        struct block_device *dev = msc_test_device(&f->t);
        if (dev != NULL || timer_ticks() >= deadline)
            return dev;
        thread_sleep_ms(10);
    }
}

static bool wait_state(struct block_device *dev, int state, uint32_t ms)
{
    uint64_t deadline = timer_deadline_ms(ms);
    while (msc_test_state(dev) != state && timer_ticks() < deadline)
        thread_sleep_ms(10);
    return msc_test_state(dev) == state;
}

/* Writable, as usbdisk=rw makes it: set here so that the test does not
 * depend on the test image's boot options (a test's own pretend disk). */
static void make_writable(struct block_device *dev)
{
    dev->read_only = false;
    dev->read_only_reason[0] = '\0';
    dev->boot_gate = false;
}

/* A GPT on `dev` with the partitions [start, start + sectors) given, and
 * the partition devices read. 0 or an error. */
static int make_table(struct block_device *dev, const uint64_t *starts, const uint64_t *sizes,
                      size_t count)
{
    static const uint8_t basic[16] = DISK_GUID_BASIC_DATA;
    struct ptable *t = kzalloc(sizeof *t);
    if (t == NULL)
        return -ENOMEM;
    int err = ptable_new(t, dev->sectors, PT_GPT);
    for (size_t i = 0; err == 0 && i < count; i++) {
        uint32_t n;
        err = ptable_add(t, starts[i], sizes[i], 0, basic, NULL, &n);
    }
    if (err == 0)
        err = ptable_write(dev, t, NULL, 0);
    ptable_free(t);
    kfree(t);
    if (err == 0 && block_scan_partitions(dev) != (int)count)
        err = -EIO;
    return err;
}

/* Copy RAM disk `from` onto `to` (same size), pages that hold anything. */
static int copy_disk(struct block_device *from, struct block_device *to)
{
    uint8_t *page = kmalloc(PAGE_SIZE);
    if (page == NULL)
        return -ENOMEM;
    int err = 0;
    for (uint64_t s = 0; err == 0 && s < from->sectors; s += 8) {
        err = from->ops->read(from, s, 8, page);
        bool empty = true;
        for (size_t i = 0; err == 0 && i < PAGE_SIZE && empty; i++)
            empty = page[i] == 0;
        if (err == 0 && !empty)
            err = to->ops->write(to, s, 8, page);
    }
    kfree(page);
    return err;
}

static uint8_t pattern(char seed, uint64_t at)
{
    return (uint8_t)(seed + (at * 7) % 23);
}

static int write_file(const char *path, char seed, size_t size)
{
    uint8_t *data = kmalloc(size);
    if (data == NULL)
        return -ENOMEM;
    for (size_t i = 0; i < size; i++)
        data[i] = pattern(seed, i);
    struct vfs_file *f;
    int err = vfs_open(path, FILE_WRITE | FILE_CREATE | FILE_TRUNCATE, &f);
    if (err == 0) {
        long n = vfs_write(f, data, size);
        err = n == (long)size ? vfs_file_sync(f) : -EIO;
        vfs_close(f);
    }
    kfree(data);
    return err;
}

/* A thread that syncs one open file (the "pending I/O"). */
struct syncer {
    struct vfs_file *file;              /* or NULL: */
    struct block_device *dev;           /* block_sync of this disk         */
    volatile int result;
    volatile bool done;
};

static int syncer_thread(void *argument)
{
    struct syncer *s = argument;
    s->result = s->file != NULL ? vfs_file_sync(s->file) : block_sync(s->dev);
    __atomic_store_n(&s->done, true, __ATOMIC_RELEASE);
    return 0;
}

static bool syncer_start(struct syncer *s)
{
    struct thread *t = thread_create("kt-usb-sync", syncer_thread, s);
    if (t == NULL)
        return false;
    thread_detach(t);
    return true;
}

/* ------------------------------------------------------------ tests -- */

/* Fill the expected content of a.bin / b.bin after the writes below. */
static void expected(uint8_t *out, size_t size, char seed, char across, char after)
{
    for (size_t i = 0; i < size; i++)
        out[i] = pattern(seed, i);
    for (size_t i = 4096; i < 4096 + 8192; i++)
        out[i] = (uint8_t)across;
    for (size_t i = 0; i < 1000; i++)
        out[i] = (uint8_t)after;
}

static bool file_is(const char *path, const uint8_t *want, size_t size)
{
    uint8_t *got = kmalloc(size + 1);
    if (got == NULL)
        return false;
    struct vfs_file *f;
    bool same = false;
    if (vfs_open(path, FILE_READ, &f) == 0) {
        same = vfs_pread(f, 0, got, size + 1) == (long)size && memcmp(got, want, size) == 0;
        vfs_close(f);
    }
    kfree(got);
    return same;
}

#define FILE_SIZE   (64 * 1024)

struct scene {
    struct block_device *backing;
    struct fake *f1, *f2;
    struct block_device *dev, *p1, *p2;
    struct crypt_volume *v;
    struct vfs_file *fa, *fb;
    struct syncer a, b;
    bool fat_mounted, ext_mounted;
    uint8_t *want;
};

/* The body of the first test; returns the line of the first failed check
 * (0: all passed), so the caller can wind everything down either way. */
#define CHECK(c) do { if (!(c)) return __LINE__; } while (0)

static int same_disk_comes_back(struct scene *s)
{
    s->backing = ramdisk_create("ktreatb", 100 * MIB_SECTORS);
    CHECK(s->backing != NULL);
    s->f1 = fake_plug(s->backing, "KT-0001");
    CHECK(s->f1 != NULL);
    s->dev = wait_device(s->f1, WAIT_MS);
    CHECK(s->dev != NULL);
    make_writable(s->dev);
    uint64_t starts[2] = { MIB_SECTORS, 42 * MIB_SECTORS };
    uint64_t sizes[2] = { 40 * MIB_SECTORS, 56 * MIB_SECTORS };
    CHECK(fat_format_fits(sizes[0]) == 0);
    CHECK(make_table(s->dev, starts, sizes, 2) == 0);
    char name[BLOCK_NAME_MAX + 4];
    ksnprintf(name, sizeof name, "%sp1", s->dev->name);
    s->p1 = block_get(name);
    ksnprintf(name, sizeof name, "%sp2", s->dev->name);
    s->p2 = block_get(name);
    CHECK(s->p1 != NULL && s->p2 != NULL);

    /* FAT on the first partition, ext4 in an encrypted volume on the
     * second (the stick's system disk and vault). */
    CHECK(fat_format(s->p1, "KTREAT") == 0);
    CHECK(storage_mount(s->p1, FAT_DIR, NULL) == 0);
    s->fat_mounted = true;
    CHECK(crypt_create(s->p2, "alice", "alice's password", CRYPT_MIN_ITERATIONS, "ktreatc0",
                       &s->v) == 0);
    CHECK(crypt_set_ready(s->v) == 0);
    CHECK(ext4_format(crypt_device(s->v), "KtReat") == 0);
    CHECK(storage_mount(crypt_device(s->v), EXT_DIR, NULL) == 0);
    s->ext_mounted = true;
    CHECK(write_file(FAT_DIR "/a.bin", 'A', FILE_SIZE) == 0);
    CHECK(write_file(EXT_DIR "/b.bin", 'B', FILE_SIZE) == 0);
    CHECK(vfs_sync_all() == 0);
    CHECK(block_sync(NULL) == 0);

    /* Open files with changes not written yet. */
    CHECK(vfs_open(FAT_DIR "/a.bin", FILE_READ | FILE_WRITE, &s->fa) == 0);
    CHECK(vfs_open(EXT_DIR "/b.bin", FILE_READ | FILE_WRITE, &s->fb) == 0);
    uint8_t chunk[8192];
    memset(chunk, 'a', sizeof chunk);
    CHECK(vfs_pwrite(s->fa, 4096, chunk, sizeof chunk) == (long)sizeof chunk);
    memset(chunk, 'b', sizeof chunk);
    CHECK(vfs_pwrite(s->fb, 4096, chunk, sizeof chunk) == (long)sizeof chunk);
    uint64_t refusals = msc_test_refusals();

    /* The controller dies with a write on its way (a.bin's sync meets the
     * dead transport), then the device is reported gone. */
    s->f1->dead = true;
    s->a.file = s->fa;
    CHECK(syncer_start(&s->a));
    thread_sleep_ms(300);
    s->f1->gone = true;
    CHECK(wait_state(s->dev, MSC_TEST_WAITING, WAIT_MS));
    CHECK(__atomic_load_n(&s->dev->reattaching, __ATOMIC_ACQUIRE));
    /* More I/O arrives while it is away: it waits too. */
    s->b.file = s->fb;
    CHECK(syncer_start(&s->b));
    thread_sleep_ms(300);
    CHECK(!s->a.done && !s->b.done);
    CHECK(__atomic_load_n(&s->f1->writes, __ATOMIC_RELAXED) > 0);   /* it had worked */

    /* The same stick comes back as a new USB device. */
    s->f2 = fake_plug(s->backing, "KT-0001");
    CHECK(s->f2 != NULL);
    struct block_device *again = wait_device(s->f2, WAIT_MS);
    CHECK(again == s->dev);             /* the same block device: usbN */
    block_put(again);
    CHECK(msc_test_state(s->dev) == MSC_TEST_ATTACHED);
    CHECK(msc_test_refusals() == refusals);
    CHECK(!__atomic_load_n(&s->dev->reattaching, __ATOMIC_ACQUIRE));
    CHECK(wait_flag(&s->f1->done, WAIT_MS));    /* the old one's thread let go */
    CHECK(wait_flag(&s->a.done, WAIT_MS) && wait_flag(&s->b.done, WAIT_MS));
    CHECK(s->a.result == 0 && s->b.result == 0);
    CHECK(__atomic_load_n(&s->f2->writes, __ATOMIC_RELAXED) > 0);   /* the kept writes */

    /* The open files carry on: written and read across the drop. ext4
     * did not turn read-only, FAT did not lose the volume. */
    memset(chunk, 'Z', 1000);
    CHECK(vfs_pwrite(s->fa, 0, chunk, 1000) == 1000);
    CHECK(vfs_pwrite(s->fb, 0, chunk, 1000) == 1000);
    CHECK(vfs_file_sync(s->fa) == 0 && vfs_file_sync(s->fb) == 0);
    CHECK(vfs_pread(s->fb, 4096, chunk, 16) == 16 && chunk[0] == 'b' && chunk[15] == 'b');
    vfs_close(s->fa);
    vfs_close(s->fb);
    s->fa = s->fb = NULL;
    CHECK(write_file(EXT_DIR "/c.bin", 'C', 4096) == 0);
    CHECK(block_sync(NULL) == 0);

    /* Read back cold, from the disk itself: unmounted, the volume closed,
     * the cache emptied, opened and mounted again. */
    CHECK(storage_unmount(EXT_DIR) == 0);
    s->ext_mounted = false;
    CHECK(crypt_close(s->v) == 0);
    s->v = NULL;
    CHECK(storage_unmount(FAT_DIR) == 0);
    s->fat_mounted = false;
    block_cache_drop_clean();
    CHECK(crypt_open(s->p2, "alice", "alice's password", "ktreatc0", &s->v) == 0);
    CHECK(storage_mount(crypt_device(s->v), EXT_DIR, NULL) == 0);
    s->ext_mounted = true;
    CHECK(storage_mount(s->p1, FAT_DIR, NULL) == 0);
    s->fat_mounted = true;
    s->want = kmalloc(FILE_SIZE);
    CHECK(s->want != NULL);
    expected(s->want, FILE_SIZE, 'A', 'a', 'Z');
    CHECK(file_is(FAT_DIR "/a.bin", s->want, FILE_SIZE));
    expected(s->want, FILE_SIZE, 'B', 'b', 'Z');
    CHECK(file_is(EXT_DIR "/b.bin", s->want, FILE_SIZE));
    return 0;
}

static void prepare_vault(void)
{
    /* As crypt_test.c: the vault must not take the test's volume as the
     * homes (and lets go of one it knows). */
    if (vault_present())
        vault_test_forget();
    vault_test_ignore_volumes(true);
}

KTEST(a_usb_disk_back_after_a_controller_reset_carries_on_with_its_volumes)
{
    prepare_vault();
    uint32_t old_ms = msc_test_set_reattach_ms(10000);
    struct scene *s = kzalloc(sizeof *s);
    KCHECK(s != NULL);
    int line = same_disk_comes_back(s);

    /* Wind down, whatever happened (a check that failed leaves its
     * pretend drives running rather than free them under a thread). */
    bool safe = (s->a.file == NULL || wait_flag(&s->a.done, 15000)) &&
                (s->b.file == NULL || wait_flag(&s->b.done, 15000));
    if (s->fa != NULL)
        vfs_close(s->fa);
    if (s->fb != NULL)
        vfs_close(s->fb);
    if (s->ext_mounted)
        storage_unmount(EXT_DIR);
    if (s->v != NULL)
        crypt_close(s->v);
    if (s->fat_mounted)
        storage_unmount(FAT_DIR);
    vfs_rmdir(EXT_DIR);
    vfs_rmdir(FAT_DIR);
    block_put(s->p1);
    block_put(s->p2);
    block_put(s->dev);
    msc_test_set_reattach_ms(0);        /* unplugged now: lost at once */
    if (s->f2 != NULL)
        s->f2->gone = true;
    if (s->f1 != NULL)
        s->f1->gone = true;
    bool done = (s->f1 == NULL || wait_flag(&s->f1->done, 15000)) &&
                (s->f2 == NULL || wait_flag(&s->f2->done, 15000));
    if (done && safe) {
        fake_free(s->f1);
        fake_free(s->f2);
        if (s->backing != NULL)
            ramdisk_destroy(s->backing);
        kfree(s->want);
        kfree(s);
    }
    msc_test_set_reattach_ms(old_ms);
    vault_test_ignore_volumes(false);
    KCHECK_EQ(line, 0);
    KCHECK(done && safe);
}

/* A raw pretend disk with a GPT and one partition, writable, with one
 * clean cached block at sector 4096 (outside the first sectors) and one
 * dirty block at sector 8192 (unwritten data: worth waiting for). */
struct raw {
    struct block_device *backing, *dev;
    struct fake *f;
    uint8_t dirty[4096];
};

static int raw_disk(struct raw *r, const char *name, const char *serial)
{
    r->backing = ramdisk_create(name, 8 * MIB_SECTORS);
    CHECK(r->backing != NULL);
    r->f = fake_plug(r->backing, serial);
    CHECK(r->f != NULL);
    r->dev = wait_device(r->f, WAIT_MS);
    CHECK(r->dev != NULL);
    make_writable(r->dev);
    uint64_t start = MIB_SECTORS, size = 4 * MIB_SECTORS;
    CHECK(make_table(r->dev, &start, &size, 1) == 0);
    uint8_t block[4096];
    for (size_t i = 0; i < sizeof block; i++)
        block[i] = pattern('R', i);
    CHECK(block_write(r->dev, 4096, 8, block) == 0);
    CHECK(block_sync(r->dev) == 0);
    block_cache_drop_clean();
    CHECK(block_read(r->dev, 4096, 8, block) == 0);             /* clean, cached */
    for (size_t i = 0; i < sizeof r->dirty; i++)
        r->dirty[i] = pattern('D', i);
    CHECK(block_write(r->dev, 8192, 8, r->dirty) == 0);         /* dirty */
    return 0;
}

struct other {
    struct block_device *backing, *dev;
    struct fake *f;
};

/* A copy of `from` with one byte of `sector` changed, plugged in with
 * `serial`: it must become a new disk (registered: dev), nothing written. */
static int plug_copy(struct other *o, struct block_device *from, const char *name,
                     uint64_t sector, const char *serial)
{
    o->backing = ramdisk_create(name, from->sectors);
    CHECK(o->backing != NULL);
    CHECK(copy_disk(from, o->backing) == 0);
    if (sector != UINT64_MAX) {
        uint8_t s[SECTOR_SIZE];
        CHECK(o->backing->ops->read(o->backing, sector, 1, s) == 0);
        s[100] ^= 0x5A;
        CHECK(o->backing->ops->write(o->backing, sector, 1, s) == 0);
    }
    o->f = fake_plug(o->backing, serial);
    CHECK(o->f != NULL);
    o->dev = wait_device(o->f, WAIT_MS);
    CHECK(o->dev != NULL);
    return 0;
}

static void other_free(struct other *o)
{
    block_put(o->dev);
    o->dev = NULL;
    bool done = true;
    if (o->f != NULL) {
        o->f->gone = true;
        done = wait_flag(&o->f->done, 15000);
        if (done)
            kfree(o->f);
        o->f = NULL;
    }
    if (o->backing != NULL && done)
        ramdisk_destroy(o->backing);
    o->backing = NULL;
}

struct scene2 {
    struct raw r;
    struct other changed_block, changed_table;
    struct fake *back;
};

static int different_disk_is_refused(struct scene2 *s)
{
    CHECK(raw_disk(&s->r, "ktreatr", "KT-0002") == 0);
    uint64_t refusals = msc_test_refusals();
    fake_reset(s->r.f, 100);
    CHECK(wait_state(s->r.dev, MSC_TEST_WAITING, WAIT_MS));

    /* Same ids, serial, size and partition table - but a block the cache
     * holds differs: another stick (a copy that went its own way). */
    CHECK(plug_copy(&s->changed_block, s->r.backing, "ktreatx", 4096 + 3, "KT-0002") == 0);
    CHECK(s->changed_block.dev != s->r.dev);
    CHECK(msc_test_refusals() == refusals + 1);
    /* The same with its partition table changed (the GPT header). */
    CHECK(plug_copy(&s->changed_table, s->r.backing, "ktreaty", 1, "KT-0002") == 0);
    CHECK(s->changed_table.dev != s->r.dev);
    CHECK(msc_test_refusals() == refusals + 2);
    /* Nothing of the waiting disk's went to either. */
    CHECK(__atomic_load_n(&s->changed_block.f->writes, __ATOMIC_RELAXED) == 0);
    CHECK(__atomic_load_n(&s->changed_table.f->writes, __ATOMIC_RELAXED) == 0);
    CHECK(msc_test_state(s->r.dev) == MSC_TEST_WAITING);

    /* The right one can still come back: its kept write goes to it. */
    s->back = fake_plug(s->r.backing, "KT-0002");
    CHECK(s->back != NULL);
    struct block_device *again = wait_device(s->back, WAIT_MS);
    CHECK(again == s->r.dev);
    block_put(again);
    CHECK(block_sync(s->r.dev) == 0);
    uint8_t block[4096];
    CHECK(s->r.backing->ops->read(s->r.backing, 8192, 8, block) == 0);
    CHECK(memcmp(block, s->r.dirty, sizeof block) == 0);
    CHECK(s->changed_block.backing->ops->read(s->changed_block.backing, 8192, 8, block) == 0);
    CHECK(memcmp(block, s->r.dirty, sizeof block) != 0);
    CHECK(__atomic_load_n(&s->changed_block.f->writes, __ATOMIC_RELAXED) == 0);
    CHECK(__atomic_load_n(&s->changed_table.f->writes, __ATOMIC_RELAXED) == 0);
    return 0;
}

KTEST(a_different_usb_disk_is_never_taken_for_one_that_went_away)
{
    uint32_t old_ms = msc_test_set_reattach_ms(10000);
    struct scene2 *s = kzalloc(sizeof *s);
    KCHECK(s != NULL);
    int line = different_disk_is_refused(s);
    block_put(s->r.dev);
    msc_test_set_reattach_ms(0);
    other_free(&s->changed_block);
    other_free(&s->changed_table);
    s->r.f->gone = true;
    bool done = wait_flag(&s->r.f->done, 15000);
    if (s->back != NULL) {
        s->back->gone = true;
        done = wait_flag(&s->back->done, 15000) && done;
    }
    if (done) {
        fake_free(s->back);
        fake_free(s->r.f);
        ramdisk_destroy(s->r.backing);
        kfree(s);
    }
    msc_test_set_reattach_ms(old_ms);
    KCHECK_EQ(line, 0);
    KCHECK(done);
}

struct scene3 {
    struct raw r;
    struct other stranger;
    struct syncer sync;
    char name[BLOCK_NAME_MAX];
};

static int disk_never_back(struct scene3 *s)
{
    CHECK(raw_disk(&s->r, "ktreatn", "KT-0003") == 0);
    strlcpy(s->name, s->r.dev->name, sizeof s->name);
    uint64_t refusals = msc_test_refusals();
    uint64_t start = timer_uptime_ms();
    fake_reset(s->r.f, 0);
    CHECK(wait_state(s->r.dev, MSC_TEST_WAITING, WAIT_MS));
    s->sync.dev = s->r.dev;
    CHECK(syncer_start(&s->sync));      /* its dirty block waits */
    /* Another stick (another serial number) meanwhile: just a new disk. */
    CHECK(plug_copy(&s->stranger, s->r.backing, "ktreats", UINT64_MAX, "KT-OTHER") == 0);
    CHECK(s->stranger.dev != s->r.dev);
    CHECK(msc_test_refusals() == refusals);
    CHECK(msc_test_state(s->r.dev) == MSC_TEST_WAITING);
    CHECK(!s->sync.done);

    /* Not back in time: lost, as before K710. */
    CHECK(wait_state(s->r.dev, MSC_TEST_LOST, WAIT_MS));
    CHECK(timer_uptime_ms() - start >= 1400);
    CHECK(wait_flag(&s->sync.done, WAIT_MS));
    CHECK(s->sync.result == -EIO);
    CHECK(__atomic_load_n(&s->stranger.f->writes, __ATOMIC_RELAXED) == 0);
    block_put(s->r.dev);
    s->r.dev = NULL;
    CHECK(wait_flag(&s->r.f->done, WAIT_MS));   /* unregistered, freed */
    CHECK(!block_exists(s->name));
    return 0;
}

KTEST(a_usb_disk_that_does_not_come_back_in_time_is_lost_as_before)
{
    uint32_t old_ms = msc_test_set_reattach_ms(1500);
    struct scene3 *s = kzalloc(sizeof *s);
    KCHECK(s != NULL);
    int line = disk_never_back(s);
    bool done = s->sync.dev == NULL || wait_flag(&s->sync.done, 15000);
    block_put(s->r.dev);
    msc_test_set_reattach_ms(0);
    other_free(&s->stranger);
    if (s->r.f != NULL) {
        s->r.f->gone = true;
        done = wait_flag(&s->r.f->done, 15000) && done;
    }
    if (done) {
        fake_free(s->r.f);
        if (s->r.backing != NULL)
            ramdisk_destroy(s->r.backing);
        kfree(s);
    }
    msc_test_set_reattach_ms(old_ms);
    KCHECK_EQ(line, 0);
    KCHECK(done);
}

KTEST(usb_string_descriptors_become_bounded_ascii)
{
    char out[16];
    const uint8_t serial[] = { 10, 3, 'K', 0, 'T', 0, '-', 0, '1', 0 };
    KCHECK(xhci_string_ascii(serial, sizeof serial, out, sizeof out));
    KCHECK_STR_EQ(out, "KT-1");
    /* Its length byte claims more than was asked: bounded by `got`. */
    const uint8_t liar[] = { 200, 3, 'A', 0, 'B', 0 };
    KCHECK(xhci_string_ascii(liar, sizeof liar, out, sizeof out));
    KCHECK_STR_EQ(out, "AB");
    /* An odd length: the half code unit is dropped. Non-ASCII: '?'. */
    const uint8_t odd[] = { 7, 3, 'x', 0, 0xE9, 0, 'y' };
    KCHECK(xhci_string_ascii(odd, sizeof odd, out, sizeof out));
    KCHECK_STR_EQ(out, "x?");
    /* Not a string descriptor, or too short: refused, out empty. */
    const uint8_t device[] = { 18, 1, 0, 2 };
    KCHECK(!xhci_string_ascii(device, sizeof device, out, sizeof out));
    KCHECK_STR_EQ(out, "");
    KCHECK(!xhci_string_ascii(serial, 1, out, sizeof out));
    /* Longer than the room: cut, always ended. */
    const uint8_t longer[] = { 22, 3, 'a', 0, 'b', 0, 'c', 0, 'd', 0, 'e', 0,
                               'f', 0, 'g', 0, 'h', 0, 'i', 0, 'j', 0 };
    char small[4];
    KCHECK(xhci_string_ascii(longer, sizeof longer, small, sizeof small));
    KCHECK_STR_EQ(small, "abc");
}
