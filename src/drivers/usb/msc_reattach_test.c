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
 *   - the USB string descriptor parser the serial numbers come from;
 *   - the disk manager neither reads a disk that is away nor starts a job
 *     on it: it would wait with the storage lock held (K712).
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
#include "fs/diskman.h"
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
#include "lib/kprintf.h"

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
    bool no_sync;                       /* refuses SYNCHRONIZE CACHE      */
    uint64_t slow_from;                 /* reads from this sector on ...  */
    uint32_t slow_ms;                   /* ... take this long (0: none)   */
    volatile bool die_on_write;         /* the next WRITE kills it (dead) */
    bool die_on_scan;                   /* the 2nd READ of sector 0 (the
                                           partition scan after the
                                           probe's) kills it: dead, gone */
    uint32_t reads_of_0;
    char died_by[THREAD_NAME_MAX];      /* ...and the thread that sent it */
    uint32_t ready_delay_ms;            /* K1425: its first TEST UNIT READY
                                           answers this late */
};

/* What the next fake_plug'd drive is like (before its thread starts). */
static bool next_no_sync;
static uint64_t next_slow_from;
static uint32_t next_slow_ms;
static bool next_die_on_scan;
static uint32_t next_ready_delay_ms;
static uint32_t next_boot_order;        /* K1425: found at boot, here */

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
        if (f->ready_delay_ms != 0) {
            uint32_t ms = f->ready_delay_ms;
            f->ready_delay_ms = 0;
            thread_sleep_ms(ms);
        }
        return 0;
    case 0x1B:                          /* START STOP UNIT */
        return 0;
    case 0x35:                          /* SYNCHRONIZE CACHE */
        return f->no_sync ? 1 : 0;
    case 0x03: {                        /* REQUEST SENSE: nothing to say, */
        uint8_t sense[18] = { 0x70, 0, 0, 0, 0, 0, 0, 10 };
        if (f->no_sync)                 /* or: no such command */
            sense[2] = 0x5;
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
        if (in && f->slow_ms != 0 && lba + n > f->slow_from)
            thread_sleep_ms(f->slow_ms);
        if (in && lba == 0 && f->die_on_scan && ++f->reads_of_0 == 2) {
            __atomic_store_n(&f->dead, true, __ATOMIC_RELEASE);
            __atomic_store_n(&f->gone, true, __ATOMIC_RELEASE);
            return -ENODEV;             /* pulled during its first scan */
        }
        if (!in && f->die_on_write) {   /* the drop meets this very write */
            strlcpy(f->died_by, thread_current()->name, sizeof f->died_by);
            f->die_on_write = false;
            __atomic_store_n(&f->dead, true, __ATOMIC_RELEASE);
            return -ENODEV;
        }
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

/* `text` (ASCII, at most 126 characters) as a USB serial number, made
 * the way xhci.c makes one: from a string descriptor. "" is none. */
static void set_serial(struct msc_serial *out, const char *text)
{
    uint8_t desc[256];
    size_t n = strlen(text);
    memset(out, 0, sizeof *out);
    if (n == 0 || n > 126)
        return;
    memset(desc, 0, sizeof desc);
    desc[0] = (uint8_t)(2 + 2 * n);
    desc[1] = 3;
    for (size_t i = 0; i < n; i++)
        desc[2 + 2 * i] = (uint8_t)text[i];
    xhci_string_serial(desc, 255, out);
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
    f->no_sync = next_no_sync;
    f->slow_from = next_slow_from;
    f->slow_ms = next_slow_ms;
    f->die_on_scan = next_die_on_scan;
    f->ready_delay_ms = next_ready_delay_ms;
    set_serial(&f->t.serial, serial);
    if (next_boot_order != 0 && msc_boot_expect(next_boot_order))
        f->t.boot_order = next_boot_order;
    struct thread *t = thread_create("kt-usb-disk", fake_thread, f);
    if (t == NULL) {
        msc_boot_done(f->t.boot_order);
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

/* K712: describing a disk that is away, and a job on it, answer at once
 * instead of waiting for it (with the storage lock held) until it comes
 * back or is lost. The cache is emptied first, so its table would have to
 * be read from the disk. */
struct scene4 {
    struct raw r;
    struct disk_layout layout;
    struct disk_job job;
    uint64_t describe_ms, job_ms;
    int described, started;
};

static int away_disk_answers_at_once(struct scene4 *s)
{
    /* raw_disk leaves a dirty block: a disk with nothing unwritten is
     * simply unplugged, only one with unwritten data is waited for. */
    CHECK(raw_disk(&s->r, "ktreatw", "KT-0004") == 0);
    fake_reset(s->r.f, 0);
    CHECK(wait_state(s->r.dev, MSC_TEST_WAITING, WAIT_MS));
    block_cache_drop_clean();
    uint64_t t0 = timer_uptime_ms();
    s->described = diskman_describe(s->r.dev->name, &s->layout);
    s->describe_ms = timer_uptime_ms() - t0;
    CHECK(s->described == 0);
    CHECK(s->layout.info.flags & DISK_WAITING);
    CHECK(!(s->layout.info.flags & DISK_EDITABLE));
    struct disk_request rq;
    memset(&rq, 0, sizeof rq);
    rq.op = DISK_OP_DELETE;
    strlcpy(rq.disk, s->r.dev->name, sizeof rq.disk);
    rq.number = 1;
    rq.expect_start = MIB_SECTORS;
    rq.expect_sectors = 4 * MIB_SECTORS;
    t0 = timer_uptime_ms();
    s->started = diskman_run(&rq, &s->job);
    s->job_ms = timer_uptime_ms() - t0;
    CHECK(s->job.state == DISK_JOB_FAILED);
    CHECK(s->job.result == -EAGAIN);
    CHECK(strstr(s->job.message, "waiting for it to come back") != NULL);
    /* Both well before the 5 s a read would have waited. */
    CHECK(s->describe_ms < 1000);
    CHECK(s->job_ms < 2000);
    CHECK(msc_test_state(s->r.dev) == MSC_TEST_WAITING);       /* still away */
    CHECK(wait_state(s->r.dev, MSC_TEST_LOST, 3 * WAIT_MS));
    return 0;
}

KTEST(a_usb_disk_that_is_away_is_described_and_refused_at_once)
{
    uint32_t old_ms = msc_test_set_reattach_ms(5000);
    struct scene4 *s = kzalloc(sizeof *s);
    KCHECK(s != NULL);
    if (s == NULL) {
        msc_test_set_reattach_ms(old_ms);
        return;
    }
    int line = away_disk_answers_at_once(s);
    kprintf("    described in %lu ms (%d), job refused in %lu ms (%d): %s\n",
            (unsigned long)s->describe_ms, s->described, (unsigned long)s->job_ms, s->started,
            s->job.message);
    bool done = true;
    if (s->r.dev != NULL)
        wait_state(s->r.dev, MSC_TEST_LOST, 3 * WAIT_MS);
    block_put(s->r.dev);
    msc_test_set_reattach_ms(0);
    if (s->r.f != NULL) {
        s->r.f->gone = true;
        done = wait_flag(&s->r.f->done, 15000);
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

/* ---------------------------------------------- the review's points -- */

/* Tear down a raw disk scene: its reference given back, every pretend
 * drive unplugged for good. True if all of them could be freed. */
static bool raw_free(struct raw *r, struct fake *more)
{
    block_put(r->dev);
    r->dev = NULL;
    msc_test_set_reattach_ms(0);
    bool done = true;
    if (r->f != NULL) {
        r->f->gone = true;
        done = wait_flag(&r->f->done, 15000);
    }
    if (more != NULL) {
        more->gone = true;
        done = wait_flag(&more->done, 15000) && done;
    }
    if (done) {
        fake_free(more);
        fake_free(r->f);
        if (r->backing != NULL)
            ramdisk_destroy(r->backing);
    }
    return done;
}

/* TWINS: two sticks without serial numbers, written from the same image.
 * A is in use (unwritten data), B is not; a reset drops both. B is lost
 * at once and comes back first: it must not be taken for A (A's kept
 * writes would go to the wrong stick) - and A itself can't be told from
 * it any more, so it is not taken back either. */
struct scene5 {
    struct raw a;
    struct other twin;                  /* B: a copy of A's disk           */
    struct fake *b_back, *a_back;
    struct block_device *b_dev, *a_dev;
    bool a_used;
};

static int twins_are_refused(struct scene5 *s)
{
    CHECK(raw_disk(&s->a, "ktreata", "") == 0);
    CHECK(plug_copy(&s->twin, s->a.backing, "ktreatb2", UINT64_MAX, "") == 0);
    CHECK(s->twin.dev != s->a.dev);     /* nothing waited: a new disk */
    block_put(s->twin.dev);
    s->twin.dev = NULL;
    /* A in use (as mounted): worth waiting for whatever the flusher has
     * written of it meanwhile. */
    block_get_user(s->a.dev);
    s->a_used = true;
    uint64_t refusals = msc_test_refusals();

    s->a.f->dead = s->twin.f->dead = true;
    thread_sleep_ms(50);
    s->a.f->gone = s->twin.f->gone = true;
    CHECK(wait_state(s->a.dev, MSC_TEST_WAITING, WAIT_MS));
    CHECK(wait_flag(&s->twin.f->done, WAIT_MS));    /* B: lost, forgotten */

    /* B comes back first. */
    s->b_back = fake_plug(s->twin.backing, "");
    CHECK(s->b_back != NULL);
    s->b_dev = wait_device(s->b_back, WAIT_MS);
    CHECK(s->b_dev != NULL && s->b_dev != s->a.dev);
    CHECK(msc_test_refusals() == refusals + 1);
    CHECK(__atomic_load_n(&s->b_back->writes, __ATOMIC_RELAXED) == 0);
    CHECK(msc_test_state(s->a.dev) == MSC_TEST_WAITING);
    /* Then A: it could be B as well - refused too. */
    s->a_back = fake_plug(s->a.backing, "");
    CHECK(s->a_back != NULL);
    s->a_dev = wait_device(s->a_back, WAIT_MS);
    CHECK(s->a_dev != NULL && s->a_dev != s->a.dev);
    CHECK(msc_test_refusals() == refusals + 2);
    CHECK(__atomic_load_n(&s->a_back->writes, __ATOMIC_RELAXED) == 0);
    /* A's kept write went nowhere; it is lost when its time is up. */
    CHECK(wait_state(s->a.dev, MSC_TEST_LOST, WAIT_MS));
    return 0;
}

/*
 * K937: a stick pulled while its own thread still reads its partition
 * table (register_new's scan, before the thread runs the disk's life).
 * The read's -ENODEV waited for the disk's thread to see it gone - the
 * same thread, so it waited out GONE_WAIT_MS and then, the device gone,
 * the whole away time (17 s in the full run, where the twin test killed
 * its second stick in that window). Now the disk's own thread never waits
 * for itself: the scan fails at once and the disk is lost and let go.
 */
KTEST(a_usb_stick_pulled_during_its_first_partition_scan_is_let_go_at_once)
{
    uint32_t old_ms = msc_test_set_reattach_ms(4000);
    struct block_device *backing = ramdisk_create("ktreatscan", 8 * MIB_SECTORS);
    KCHECK(backing != NULL);
    struct fake *f = NULL;
    if (backing != NULL) {
        next_die_on_scan = true;
        f = fake_plug(backing, "");
        next_die_on_scan = false;
    }
    bool quick = f != NULL && wait_flag(&f->done, 3000);
    bool died = f != NULL && __atomic_load_n(&f->gone, __ATOMIC_ACQUIRE);
    /* Freed only once its thread is done (else it is still in use). */
    bool done = f == NULL || quick || wait_flag(&f->done, 30000);
    if (done) {
        kfree(f);
        if (backing != NULL)
            ramdisk_destroy(backing);
    }
    msc_test_set_reattach_ms(old_ms);
    KCHECK(f != NULL);
    KCHECK(died);                       /* (the scan's read met it) */
    KCHECK(quick);
    KCHECK(done);
}

KTEST(a_twin_usb_stick_that_dropped_too_is_never_taken_for_the_other)
{
    uint32_t old_ms = msc_test_set_reattach_ms(4000);
    struct scene5 *s = kzalloc(sizeof *s);
    KCHECK(s != NULL);
    int line = twins_are_refused(s);
    if (s->a_used)
        block_put_user(s->a.dev);
    block_put(s->b_dev);
    block_put(s->a_dev);
    other_free(&s->twin);
    struct fake *backs[2] = { s->b_back, s->a_back };
    bool done = true;
    for (int i = 0; i < 2; i++)
        if (backs[i] != NULL) {
            backs[i]->gone = true;
            done = wait_flag(&backs[i]->done, 15000) && done;
        }
    done = raw_free(&s->a, NULL) && done;
    if (done) {
        fake_free(s->b_back);
        fake_free(s->a_back);
        kfree(s);
    }
    msc_test_set_reattach_ms(old_ms);
    KCHECK_EQ(line, 0);
    KCHECK(done);
}

/* A whole block of `seed`, written past the cache (as an encrypted
 * volume writes): the drive took it, nothing flushed it yet. */
static int write_past_cache(struct block_device *dev, uint64_t sector, char seed)
{
    uint8_t block[4096];
    for (size_t i = 0; i < sizeof block; i++)
        block[i] = pattern(seed, i + sector);
    return block_write_direct(dev, sector, 8, block);
}

/* THE DRIVE'S OWN CACHE: the drive took a write, then lost its power in
 * the gap (the write is not on it when it is back): not taken back. */
struct scene6 {
    struct raw r;
    struct other back;
};

static int lost_cache_is_refused(struct scene6 *s)
{
    CHECK(raw_disk(&s->r, "ktreatc", "KT-0006") == 0);
    CHECK(write_past_cache(s->r.dev, 12288, 'N') == 0);
    uint8_t old[4096];
    memset(old, 0, sizeof old);         /* what the medium held before */
    uint64_t refusals = msc_test_refusals();
    fake_reset(s->r.f, 50);
    CHECK(wait_state(s->r.dev, MSC_TEST_WAITING, WAIT_MS));
    /* The drive lost its cache: the write never reached the medium. */
    CHECK(s->r.backing->ops->write(s->r.backing, 12288, 8, old) == 0);
    CHECK(plug_copy(&s->back, s->r.backing, "ktreatc2", UINT64_MAX, "KT-0006") == 0);
    CHECK(s->back.dev != s->r.dev);
    CHECK(msc_test_refusals() == refusals + 1);
    CHECK(__atomic_load_n(&s->back.f->writes, __ATOMIC_RELAXED) == 0);
    CHECK(wait_state(s->r.dev, MSC_TEST_LOST, WAIT_MS));
    return 0;
}

KTEST(a_usb_disk_that_lost_writes_in_the_drop_is_not_taken_back)
{
    uint32_t old_ms = msc_test_set_reattach_ms(4000);
    struct scene6 *s = kzalloc(sizeof *s);
    KCHECK(s != NULL);
    int line = lost_cache_is_refused(s);
    other_free(&s->back);
    bool done = raw_free(&s->r, NULL);
    if (done)
        kfree(s);
    msc_test_set_reattach_ms(old_ms);
    KCHECK_EQ(line, 0);
    KCHECK(done);
}

/* More writes since the last flush than the driver can check: the disk is
 * taken back (the newest are there), but with a LASTING error, as for
 * any lost write: a sync that waited through the drop, the background
 * flusher's sync, and every sync and fsync after them say -EIO; the disk
 * stays readable (read-only). */
#define UNCHECKED_AT    (44 * MIB_SECTORS)
#define UNCHECKED_DIR   "/tmp/ktreat_unchk"

struct scene7 {
    struct raw r;
    struct block_device *p1;
    struct vfs_file *file;
    struct fake *back;
    struct syncer sync;
    bool mounted;
};

static int unchecked_writes_are_a_lasting_error(struct scene7 *s)
{
    s->r.backing = ramdisk_create("ktreatd", 48 * MIB_SECTORS);
    CHECK(s->r.backing != NULL);
    s->r.f = fake_plug(s->r.backing, "KT-0007");
    CHECK(s->r.f != NULL);
    s->r.dev = wait_device(s->r.f, WAIT_MS);
    CHECK(s->r.dev != NULL);
    make_writable(s->r.dev);
    uint64_t start = MIB_SECTORS, size = 40 * MIB_SECTORS;
    CHECK(make_table(s->r.dev, &start, &size, 1) == 0);
    char name[BLOCK_NAME_MAX + 4];
    ksnprintf(name, sizeof name, "%sp1", s->r.dev->name);
    s->p1 = block_get(name);
    CHECK(s->p1 != NULL);
    CHECK(fat_format(s->p1, "KTUNCHK") == 0);
    CHECK(storage_mount(s->p1, UNCHECKED_DIR, NULL) == 0);
    s->mounted = true;
    CHECK(write_file(UNCHECKED_DIR "/u.bin", 'u', 4096) == 0);
    CHECK(vfs_open(UNCHECKED_DIR "/u.bin", FILE_READ, &s->file) == 0);
    CHECK(block_sync(s->r.dev) == 0);   /* nothing cached left to write: */
    for (uint64_t i = 0; i < 40; i++)   /* the sync below only flushes  */
        CHECK(write_past_cache(s->r.dev, UNCHECKED_AT + i * 8, 'W') == 0);
    uint64_t refusals = msc_test_refusals();
    /* A sync on its way when the controller dies: it waits through the
     * drop, and its flush goes to the disk that came back. */
    s->r.f->dead = true;
    s->sync.dev = s->r.dev;
    CHECK(syncer_start(&s->sync));
    thread_sleep_ms(200);
    s->r.f->gone = true;
    CHECK(wait_state(s->r.dev, MSC_TEST_WAITING, WAIT_MS));
    s->back = fake_plug(s->r.backing, "KT-0007");
    CHECK(s->back != NULL);
    struct block_device *again = wait_device(s->back, WAIT_MS);
    CHECK(again == s->r.dev);
    block_put(again);
    CHECK(msc_test_refusals() == refusals);
    CHECK(wait_flag(&s->sync.done, WAIT_MS));
    CHECK(s->sync.result == -EIO);      /* not told "safe" */
    /* The background flusher's sync goes first (its result is not seen
     * by anyone): every later one still hears it. */
    block_sync_background();
    CHECK(block_sync(s->r.dev) == -EIO);
    CHECK(vfs_file_sync(s->file) == -EIO);
    CHECK(block_sync(s->r.dev) == -EIO);
    CHECK(s->r.dev->read_only);
    /* Still readable: its writes are all there. */
    uint8_t block[4096];
    CHECK(block_read(s->r.dev, UNCHECKED_AT + 39 * 8, 8, block) == 0);
    CHECK(block[0] == pattern('W', UNCHECKED_AT + 39 * 8));
    CHECK(vfs_pread(s->file, 0, block, 16) == 16 && block[0] == pattern('u', 0));
    return 0;
}

KTEST(a_usb_disk_back_with_unchecked_writes_keeps_a_lasting_error)
{
    uint32_t old_ms = msc_test_set_reattach_ms(10000);
    struct scene7 *s = kzalloc(sizeof *s);
    KCHECK(s != NULL);
    int line = unchecked_writes_are_a_lasting_error(s);
    bool done = s->sync.dev == NULL || wait_flag(&s->sync.done, 30000);
    if (s->file != NULL)
        vfs_close(s->file);
    if (s->mounted)
        storage_unmount(UNCHECKED_DIR);
    vfs_rmdir(UNCHECKED_DIR);
    block_put(s->p1);
    done = raw_free(&s->r, s->back) && done;
    if (done)
        kfree(s);
    msc_test_set_reattach_ms(old_ms);
    KCHECK_EQ(line, 0);
    KCHECK(done);
}

/* F4: a write that covers part of an earlier one (its first block, not
 * its last) leaves the last block to check: lost in the drop, refused. */
struct scene10 {
    struct raw r;
    struct other back;
};

static int last_block_is_checked(struct scene10 *s)
{
    CHECK(raw_disk(&s->r, "ktreatl", "KT-0010") == 0);
    CHECK(block_sync(s->r.dev) == 0);
    /* Two blocks in one command, then its first block again. */
    uint8_t two[8192];
    for (size_t i = 0; i < sizeof two; i++)
        two[i] = pattern('T', i);
    CHECK(block_write_direct(s->r.dev, 12288, 16, two) == 0);
    CHECK(write_past_cache(s->r.dev, 12288, 'F') == 0);
    uint64_t refusals = msc_test_refusals();
    fake_reset(s->r.f, 50);
    CHECK(wait_state(s->r.dev, MSC_TEST_WAITING, WAIT_MS));
    /* The drive lost the second block of the first write only. */
    uint8_t old[4096];
    memset(old, 0, sizeof old);
    CHECK(s->r.backing->ops->write(s->r.backing, 12296, 8, old) == 0);
    CHECK(plug_copy(&s->back, s->r.backing, "ktreatl2", UINT64_MAX, "KT-0010") == 0);
    CHECK(s->back.dev != s->r.dev);
    CHECK(msc_test_refusals() == refusals + 1);
    CHECK(__atomic_load_n(&s->back.f->writes, __ATOMIC_RELAXED) == 0);
    CHECK(wait_state(s->r.dev, MSC_TEST_LOST, WAIT_MS));
    return 0;
}

KTEST(a_usb_disk_that_lost_the_last_block_of_a_write_is_not_taken_back)
{
    uint32_t old_ms = msc_test_set_reattach_ms(4000);
    struct scene10 *s = kzalloc(sizeof *s);
    KCHECK(s != NULL);
    int line = last_block_is_checked(s);
    other_free(&s->back);
    bool done = raw_free(&s->r, NULL);
    if (done)
        kfree(s);
    msc_test_set_reattach_ms(old_ms);
    KCHECK_EQ(line, 0);
    KCHECK(done);
}

/* F4: a write whose first and last block were both written again since,
 * but not its middle, can't be checked any more: taken back with the
 * lasting error. */
struct scene11 {
    struct raw r;
    struct fake *back;
};

static int overwritten_ends_are_unchecked(struct scene11 *s)
{
    CHECK(raw_disk(&s->r, "ktreatm", "KT-0011") == 0);
    CHECK(block_sync(s->r.dev) == 0);
    uint8_t three[3 * 4096];
    for (size_t i = 0; i < sizeof three; i++)
        three[i] = pattern('3', i);
    CHECK(block_write_direct(s->r.dev, 12288, 24, three) == 0);
    CHECK(write_past_cache(s->r.dev, 12288, 'a') == 0);         /* its first */
    CHECK(write_past_cache(s->r.dev, 12288 + 16, 'z') == 0);    /* its last  */
    fake_reset(s->r.f, 50);
    CHECK(wait_state(s->r.dev, MSC_TEST_WAITING, WAIT_MS));
    s->back = fake_plug(s->r.backing, "KT-0011");
    CHECK(s->back != NULL);
    struct block_device *again = wait_device(s->back, WAIT_MS);
    CHECK(again == s->r.dev);
    block_put(again);
    CHECK(block_sync(s->r.dev) == -EIO);
    return 0;
}

KTEST(a_usb_disk_back_with_a_write_it_cannot_check_keeps_a_lasting_error)
{
    uint32_t old_ms = msc_test_set_reattach_ms(10000);
    struct scene11 *s = kzalloc(sizeof *s);
    KCHECK(s != NULL);
    int line = overwritten_ends_are_unchecked(s);
    bool done = raw_free(&s->r, s->back);
    if (done)
        kfree(s);
    msc_test_set_reattach_ms(old_ms);
    KCHECK_EQ(line, 0);
    KCHECK(done);
}

/* F3: a bridge without SYNCHRONIZE CACHE: each sync is its flush point.
 * Many writes, a sync, a drop: taken back with no error (before, the
 * writes counted as never flushed, and the disk came back with the
 * lasting error every time). */
struct scene12 {
    struct raw r;
    struct fake *back;
};

static int no_cache_sync_bridge_flushes_at_sync(struct scene12 *s)
{
    next_no_sync = true;
    int made = raw_disk(&s->r, "ktreatn", "KT-0012");
    next_no_sync = false;
    CHECK(made == 0);
    CHECK(block_sync(s->r.dev) == 0);
    for (uint64_t i = 0; i < 40; i++)
        CHECK(write_past_cache(s->r.dev, 12288 + i * 8, 'N') == 0);
    CHECK(block_sync(s->r.dev) == 0);
    block_get_user(s->r.dev);           /* in use: worth waiting for */
    fake_reset(s->r.f, 50);
    bool waited = wait_state(s->r.dev, MSC_TEST_WAITING, WAIT_MS);
    if (waited) {
        next_no_sync = true;
        s->back = fake_plug(s->r.backing, "KT-0012");
        next_no_sync = false;
    }
    struct block_device *again = s->back != NULL ? wait_device(s->back, WAIT_MS) : NULL;
    block_put_user(s->r.dev);
    CHECK(waited && again == s->r.dev);
    block_put(again);
    CHECK(block_sync(s->r.dev) == 0);
    CHECK(!s->r.dev->read_only);
    return 0;
}

KTEST(a_usb_disk_without_cache_flush_is_flushed_by_each_sync)
{
    uint32_t old_ms = msc_test_set_reattach_ms(10000);
    struct scene12 *s = kzalloc(sizeof *s);
    KCHECK(s != NULL);
    int line = no_cache_sync_bridge_flushes_at_sync(s);
    bool done = raw_free(&s->r, s->back);
    if (done)
        kfree(s);
    msc_test_set_reattach_ms(old_ms);
    KCHECK_EQ(line, 0);
    KCHECK(done);
}

/* F5: the content check of a device that came back has one deadline
 * (CHECK_MS, 10 s) for all its reads: a device whose every read of the
 * written area takes 700 ms (32 checkpoints: over 22 s) is refused
 * after about 10 s - msc_lock is not held for longer. */
struct scene13 {
    struct raw r;
    struct other back;
};

static int slow_device_check_ends(struct scene13 *s)
{
    CHECK(raw_disk(&s->r, "ktreats", "KT-0013") == 0);
    CHECK(block_sync(s->r.dev) == 0);
    for (uint64_t i = 0; i < 40; i++)
        CHECK(write_past_cache(s->r.dev, 12288 + i * 8, 'S') == 0);
    uint64_t refusals = msc_test_refusals();
    fake_reset(s->r.f, 50);
    CHECK(wait_state(s->r.dev, MSC_TEST_WAITING, WAIT_MS));
    s->back.backing = ramdisk_create("ktreats2", s->r.backing->sectors);
    CHECK(s->back.backing != NULL);
    CHECK(copy_disk(s->r.backing, s->back.backing) == 0);
    next_slow_from = 12288;
    next_slow_ms = 700;
    s->back.f = fake_plug(s->back.backing, "KT-0013");
    next_slow_ms = 0;
    CHECK(s->back.f != NULL);
    uint64_t start = timer_ticks();
    for (int i = 0; i < 16000 && msc_test_refusals() == refusals; i++)
        thread_sleep_ms(1);
    uint64_t took = timer_ticks_to_ms(timer_ticks() - start);
    CHECK(msc_test_refusals() == refusals + 1);
    CHECK(took < 14000);
    s->back.dev = wait_device(s->back.f, 30000);
    CHECK(s->back.dev != NULL && s->back.dev != s->r.dev);
    return 0;
}

KTEST(a_usb_disk_too_slow_to_check_is_refused_in_time)
{
    uint32_t old_ms = msc_test_set_reattach_ms(4000);
    struct scene13 *s = kzalloc(sizeof *s);
    KCHECK(s != NULL);
    int line = slow_device_check_ends(s);
    next_slow_ms = 0;
    if (s->back.f != NULL && s->back.dev == NULL)
        s->back.dev = wait_device(s->back.f, 60000);
    other_free(&s->back);
    bool done = raw_free(&s->r, NULL);
    if (done)
        kfree(s);
    msc_test_set_reattach_ms(old_ms);
    KCHECK_EQ(line, 0);
    KCHECK(done);
}

/* The entry for `name` in a block_io_snapshot, or false. */
static bool io_of(const char *name, struct block_io_info *out)
{
    static struct block_io_info all[32];
    size_t count = block_io_snapshot(all, 32);
    for (size_t i = 0; i < count; i++)
        if (strcmp(all[i].name, name) == 0) {
            *out = all[i];
            return true;
        }
    return false;
}

/* While a USB disk waits, the other disks carry on: the flusher writes
 * theirs (it sits neither in the waiting disk's FAT volume's sync nor in
 * its writeback), and making room in a full cache does not write the
 * waiting disk's dirty block. The listing shows the disk as waiting. */
#define WAIT_DIR        "/tmp/ktreat_wait"
#define WAIT_DIRTY      (45 * MIB_SECTORS)

struct scene8 {
    struct raw r;
    struct block_device *p1, *ram;
    struct vfs_file *file;
    struct fake *back;
    uint64_t old_limit;
    bool limited, mounted;
};

static int others_carry_on(struct scene8 *s)
{
    /* A stick with a mounted FAT volume, a file open with a change not
     * written yet, and a dirty block outside the volume. */
    s->r.backing = ramdisk_create("ktreatw", 48 * MIB_SECTORS);
    CHECK(s->r.backing != NULL);
    s->r.f = fake_plug(s->r.backing, "KT-0008");
    CHECK(s->r.f != NULL);
    s->r.dev = wait_device(s->r.f, WAIT_MS);
    CHECK(s->r.dev != NULL);
    make_writable(s->r.dev);
    uint64_t start = MIB_SECTORS, size = 40 * MIB_SECTORS;
    CHECK(fat_format_fits(size) == 0);
    CHECK(make_table(s->r.dev, &start, &size, 1) == 0);
    char name[BLOCK_NAME_MAX + 4];
    ksnprintf(name, sizeof name, "%sp1", s->r.dev->name);
    s->p1 = block_get(name);
    CHECK(s->p1 != NULL);
    CHECK(fat_format(s->p1, "KTWAIT") == 0);
    CHECK(storage_mount(s->p1, WAIT_DIR, NULL) == 0);
    s->mounted = true;
    CHECK(write_file(WAIT_DIR "/w.bin", 'w', 8192) == 0);
    CHECK(vfs_open(WAIT_DIR "/w.bin", FILE_READ | FILE_WRITE, &s->file) == 0);
    uint8_t block[4096];
    memset(block, 'v', sizeof block);
    CHECK(vfs_pwrite(s->file, 0, block, sizeof block) == (long)sizeof block);
    for (size_t i = 0; i < sizeof s->r.dirty; i++)
        s->r.dirty[i] = pattern('D', i);
    CHECK(block_write(s->r.dev, WAIT_DIRTY, 8, s->r.dirty) == 0);

    s->ram = ramdisk_create("ktreatq", 4 * MIB_SECTORS);
    CHECK(s->ram != NULL);
    if (block_register(s->ram) < 0) {
        ramdisk_destroy(s->ram);
        s->ram = NULL;
    }
    CHECK(s->ram != NULL);              /* plugged after usbN: synced after */
    fake_reset(s->r.f, 0);
    CHECK(wait_state(s->r.dev, MSC_TEST_WAITING, WAIT_MS));
    struct block_io_info info;
    CHECK(io_of(s->r.dev->name, &info) && info.waiting);
    CHECK(io_of("ktreatq", &info) && !info.waiting);

    /* The flusher (every 5 s) writes the other disk's block. */
    memset(block, 'q', sizeof block);
    CHECK(block_write(s->ram, 0, 8, block) == 0);
    uint64_t deadline = timer_deadline_ms(12000);
    while (block_has_unwritten(s->ram) && timer_ticks() < deadline)
        thread_sleep_ms(50);
    CHECK(!block_has_unwritten(s->ram));
    CHECK(block_has_unwritten(s->r.dev));   /* still kept for it */

    /* A full cache: blocks of the other disk are read without waiting
     * for the waiting disk's dirty blocks to be written. */
    block_cache_drop_clean();
    s->old_limit = block_cache_set_limit(16);
    s->limited = true;
    uint64_t began = timer_uptime_ms();
    bool read_all = true;
    for (uint64_t b = 0; b < 400 && read_all; b++)
        read_all = block_read(s->ram, b * 8, 8, block) == 0;
    CHECK(read_all);
    CHECK(timer_uptime_ms() - began < 5000);
    block_cache_set_limit(s->old_limit);
    s->limited = false;
    CHECK(block_has_unwritten(s->r.dev));

    /* Back: what it kept goes to it. */
    s->back = fake_plug(s->r.backing, "KT-0008");
    CHECK(s->back != NULL);
    struct block_device *again = wait_device(s->back, WAIT_MS);
    CHECK(again == s->r.dev);
    block_put(again);
    CHECK(io_of(s->r.dev->name, &info) && !info.waiting);
    CHECK(vfs_file_sync(s->file) == 0);
    CHECK(block_sync(s->r.dev) == 0);
    CHECK(s->r.backing->ops->read(s->r.backing, WAIT_DIRTY, 8, block) == 0);
    CHECK(memcmp(block, s->r.dirty, sizeof block) == 0);
    CHECK(vfs_pread(s->file, 0, block, 16) == 16 && block[0] == 'v' && block[15] == 'v');
    return 0;
}

KTEST(a_waiting_usb_disk_does_not_hold_up_the_other_disks)
{
    uint32_t old_ms = msc_test_set_reattach_ms(20000);
    struct scene8 *s = kzalloc(sizeof *s);
    KCHECK(s != NULL);
    int line = others_carry_on(s);
    if (s->limited)
        block_cache_set_limit(s->old_limit);
    if (s->file != NULL)
        vfs_close(s->file);
    if (s->mounted)
        storage_unmount(WAIT_DIR);
    vfs_rmdir(WAIT_DIR);
    block_put(s->p1);
    if (s->ram != NULL) {
        block_sync(s->ram);
        block_unregister(s->ram);
        ramdisk_destroy(s->ram);
    }
    bool done = raw_free(&s->r, s->back);
    if (done)
        kfree(s);
    msc_test_set_reattach_ms(old_ms);
    KCHECK_EQ(line, 0);
    KCHECK(done);
}

/* K1142: the drop came while the FLUSHER was writing to the disk. The
 * test above met it by chance (2 runs of 3, 1 CPU: its FAT volume's
 * change and the drop fell into one of the flusher's rounds): that write
 * waits for the disk to come back (up to the reattach time), and before
 * K1142 the whole round waited with it - the other disks' dirty blocks
 * were not written for 20 s. Now the flusher hands its rounds to a spare
 * flusher thread before it waits (block.c, THE FLUSHER HANDS ITS ROUNDS
 * ON). Here the drive dies at the flusher's own write, every time. */
struct scene8b {
    struct raw r;
    struct block_device *ram;
    struct fake *back;
};

static int flusher_caught_in_the_drop(struct scene8b *s)
{
    CHECK(raw_disk(&s->r, "ktreatd", "KT-0018") == 0);   /* a dirty block at 8192 */
    s->ram = ramdisk_create("ktreatr", 4 * MIB_SECTORS);
    CHECK(s->ram != NULL);
    if (block_register(s->ram) < 0) {
        ramdisk_destroy(s->ram);
        s->ram = NULL;
    }
    CHECK(s->ram != NULL);              /* plugged after usbN: synced after */
    uint64_t handovers = block_test_flusher_handovers();
    s->r.f->die_on_write = true;        /* nobody else writes it: the flusher */
    /* Dirty once more, after the arming: had a round written it already,
     * the next one now meets the drop. */
    CHECK(block_write(s->r.dev, 8192, 8, s->r.dirty) == 0);
    CHECK(wait_flag(&s->r.f->dead, 12000));
    s->r.f->gone = true;                /* the controller reports it gone */
    CHECK(strcmp(s->r.f->died_by, "disk flusher") == 0);
    CHECK(wait_state(s->r.dev, MSC_TEST_WAITING, WAIT_MS));

    /* The flusher's write waits for the disk; the other disk's block is
     * written all the same, by the next round (every 5 s). */
    uint8_t block[4096];
    memset(block, 'q', sizeof block);
    CHECK(block_write(s->ram, 0, 8, block) == 0);
    uint64_t deadline = timer_deadline_ms(12000);
    while (block_has_unwritten(s->ram) && timer_ticks() < deadline)
        thread_sleep_ms(50);
    CHECK(!block_has_unwritten(s->ram));
    CHECK(block_test_flusher_handovers() > handovers);
    CHECK(block_has_unwritten(s->r.dev));   /* still kept for it */

    /* Back: the write that waited goes to it. */
    s->back = fake_plug(s->r.backing, "KT-0018");
    CHECK(s->back != NULL);
    struct block_device *again = wait_device(s->back, WAIT_MS);
    CHECK(again == s->r.dev);
    block_put(again);
    CHECK(block_sync(s->r.dev) == 0);
    CHECK(s->r.backing->ops->read(s->r.backing, 8192, 8, block) == 0);
    CHECK(memcmp(block, s->r.dirty, sizeof block) == 0);
    return 0;
}

KTEST(a_usb_disk_that_drops_during_the_flushers_write_does_not_hold_up_the_others)
{
    uint32_t old_ms = msc_test_set_reattach_ms(20000);
    struct scene8b *s = kzalloc(sizeof *s);
    KCHECK(s != NULL);
    int line = flusher_caught_in_the_drop(s);
    if (s->ram != NULL) {
        block_sync(s->ram);
        block_unregister(s->ram);
        ramdisk_destroy(s->ram);
    }
    bool done = raw_free(&s->r, s->back);
    if (done)
        kfree(s);
    msc_test_set_reattach_ms(old_ms);
    KCHECK_EQ(line, 0);
    KCHECK(done);
}

/* At shutdown a waiting disk is not waited for: a sync of it ends at once
 * (its data can't be written: -EIO) and the disk is lost. */
struct scene9 {
    struct raw r;
    struct syncer sync;
    bool stopping;
};

static int shutdown_does_not_wait(struct scene9 *s)
{
    CHECK(raw_disk(&s->r, "ktreats", "KT-0009") == 0);
    fake_reset(s->r.f, 0);
    CHECK(wait_state(s->r.dev, MSC_TEST_WAITING, WAIT_MS));
    s->sync.dev = s->r.dev;
    CHECK(syncer_start(&s->sync));
    thread_sleep_ms(300);
    CHECK(!s->sync.done);
    uint64_t start = timer_uptime_ms();
    block_set_shutting_down(true);
    s->stopping = true;
    CHECK(wait_flag(&s->sync.done, 3000));
    CHECK(s->sync.result == -EIO);
    CHECK(wait_state(s->r.dev, MSC_TEST_LOST, 3000));
    CHECK(timer_uptime_ms() - start < 3000);
    block_set_shutting_down(false);
    s->stopping = false;
    return 0;
}

KTEST(a_waiting_usb_disk_is_not_waited_for_at_shutdown)
{
    uint32_t old_ms = msc_test_set_reattach_ms(20000);
    struct scene9 *s = kzalloc(sizeof *s);
    KCHECK(s != NULL);
    int line = shutdown_does_not_wait(s);
    if (s->stopping)
        block_set_shutting_down(false);
    bool done = s->sync.dev == NULL || wait_flag(&s->sync.done, 30000);
    done = raw_free(&s->r, NULL) && done;
    if (done)
        kfree(s);
    msc_test_set_reattach_ms(old_ms);
    KCHECK_EQ(line, 0);
    KCHECK(done);
}

/* The number in "usbN" (-1 if the name isn't one). */
static int usb_number(const struct block_device *dev)
{
    if (strncmp(dev->name, "usb", 3) != 0 || dev->name[3] < '0' || dev->name[3] > '9')
        return -1;
    int n = 0;
    for (const char *p = dev->name + 3; *p >= '0' && *p <= '9'; p++)
        n = n * 10 + (*p - '0');
    return n;
}

/* K1425: two sticks present at boot are named in root-port order however
 * fast each answers - the one on the lower port answers last here, and
 * still gets the lower name. A stick that doesn't answer in time holds
 * up the other only for the bound. */
KTEST(usb_sticks_found_at_boot_are_named_in_port_order)
{
    struct block_device *ram_a = ramdisk_create("ktorda", MIB_SECTORS);
    struct block_device *ram_b = ramdisk_create("ktordb", MIB_SECTORS);
    KCHECK(ram_a != NULL && ram_b != NULL);
    if (ram_a == NULL || ram_b == NULL)
        goto out;
    for (int round = 0; round < 2; round++) {
        /* Round 0: port 1 answers 600 ms late, port 2 at once. Round 1:
         * the bound cut to 200 ms and port 1 answering 1.5 s late: port 2
         * doesn't wait for it past the bound. */
        uint32_t old_wait = msc_test_set_boot_wait_ms(round == 0 ? 0 : 200);
        msc_boot_scan_begin();                  /* a controller's first scan */
        next_boot_order = 0x00120001;           /* port 1 */
        next_ready_delay_ms = round == 0 ? 600 : 1500;
        struct fake *low = fake_plug(ram_a, round == 0 ? "ORDERLOW0" : "ORDERLOW1");
        next_boot_order = 0x00120002;           /* port 2 */
        next_ready_delay_ms = 0;
        struct fake *high = fake_plug(ram_b, round == 0 ? "ORDERHIGH0" : "ORDERHIGH1");
        next_boot_order = 0;
        thread_sleep_ms(50);                    /* the scan goes on a moment */
        msc_boot_scan_end();
        KCHECK(low != NULL && high != NULL);
        struct block_device *dev_high = high != NULL ? wait_device(high, WAIT_MS) : NULL;
        /* (round 1: the high one is named while the low one still waits
         * for its first answer) */
        struct block_device *early = low != NULL ? msc_test_device(&low->t) : NULL;
        bool low_named_first = early != NULL;
        block_put(early);
        struct block_device *dev_low = low != NULL ? wait_device(low, WAIT_MS) : NULL;
        KCHECK(dev_low != NULL && dev_high != NULL);
        if (dev_low != NULL && dev_high != NULL) {
            kprintf("[ktest] K1425 round %d: port 1 is %s, port 2 is %s\n", round,
                    dev_low->name, dev_high->name);
            if (round == 0)
                KCHECK(usb_number(dev_low) >= 0 && usb_number(dev_low) < usb_number(dev_high));
            else
                KCHECK(!low_named_first && usb_number(dev_high) < usb_number(dev_low));
        }
        block_put(dev_low);
        block_put(dev_high);
        fake_free(low);
        fake_free(high);
        msc_test_set_boot_wait_ms(old_wait);
    }
out:
    if (ram_a != NULL)
        ramdisk_destroy(ram_a);
    if (ram_b != NULL)
        ramdisk_destroy(ram_b);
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
    /* A reply shorter than its length byte says (asked 255 into a zeroed
     * buffer): it ends where the device's bytes end, not padded. */
    uint8_t reply_buf[255];
    memset(reply_buf, 0, sizeof reply_buf);
    reply_buf[0] = 40;
    reply_buf[1] = 3;
    reply_buf[2] = 'S';
    reply_buf[4] = 'N';
    KCHECK_EQ(xhci_string_units(reply_buf, sizeof reply_buf), 4);
    KCHECK(xhci_string_ascii(reply_buf, sizeof reply_buf, out, sizeof out));
    KCHECK_STR_EQ(out, "SN");
    KCHECK_EQ(xhci_string_units(device, sizeof device), -1);

    /* Long serial numbers are kept whole: two of 126 characters that
     * differ only in the last are different; non-ASCII ones that print
     * the same are different too. */
    static struct msc_serial a, b;
    memset(reply_buf, 0, sizeof reply_buf);
    reply_buf[0] = 254;
    reply_buf[1] = 3;
    for (int i = 0; i < 126; i++)
        reply_buf[2 + 2 * i] = (uint8_t)('0' + i % 10);
    KCHECK(xhci_string_serial(reply_buf, sizeof reply_buf, &a));
    reply_buf[2 + 2 * 125] = 'x';
    KCHECK(xhci_string_serial(reply_buf, sizeof reply_buf, &b));
    KCHECK_EQ(a.length, 252);
    KCHECK_EQ(strlen(a.text), 126);
    KCHECK(memcmp(a.bytes, b.bytes, a.length) != 0);
    const uint8_t e_acute[] = { 6, 3, 'A', 0, 0xE9, 0 }, e_grave[] = { 6, 3, 'A', 0, 0xE8, 0 };
    KCHECK(xhci_string_serial(e_acute, sizeof e_acute, &a));
    KCHECK(xhci_string_serial(e_grave, sizeof e_grave, &b));
    KCHECK_STR_EQ(a.text, b.text);      /* both print "A?" */
    KCHECK(a.length == b.length && memcmp(a.bytes, b.bytes, a.length) != 0);
    /* Not a string descriptor: none. */
    KCHECK(!xhci_string_serial(device, sizeof device, &a));
    KCHECK_EQ(a.length, 0);
}
