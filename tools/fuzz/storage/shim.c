/*
 * shim.c - the kernel services the host build of the parsers calls. See
 * shim.h. Everything here is deliberately simple and strict: the point is
 * to let AddressSanitizer and UndefinedBehaviorSanitizer watch the real
 * kernel code, not to emulate the kernel.
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "drivers/driver_list.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include "shim.h"
#include "mm/kheap.h"
#include "sync/mutex.h"
#include "sched/thread.h"
#include "lib/errno.h"
#include "lib/klog.h"
#include "lib/panic.h"
#include "proc/cred.h"
#include "fs/vfs.h"
#include "boot/boot_info.h"

int fuzz_block_users;

/* ------------------------------------------------------------ the heap -- */

/* malloc, so the sanitizers track every allocation: overflows, use after
 * free and leaks in the kernel code are found. Like the kernel's heap, a
 * request for 0 bytes or an absurd size gets NULL (and the kernel code
 * must cope) - the sanitizer would otherwise abort on a huge request. */
#define HEAP_LIMIT (256u << 20)

void *kmalloc(size_t size)
{
    if (size == 0 || size > HEAP_LIMIT)
        return NULL;
    return malloc(size);
}

void *kzalloc(size_t size)
{
    if (size == 0 || size > HEAP_LIMIT)
        return NULL;
    return calloc(1, size);
}

void *kcalloc(size_t count, size_t size)
{
    if (count != 0 && size > HEAP_LIMIT / count)
        return NULL;
    return kzalloc(count * size);
}

void *krealloc(void *ptr, size_t size)
{
    if (size == 0 || size > HEAP_LIMIT)
        return NULL;
    return realloc(ptr, size);
}

void kfree(void *ptr)
{
    free(ptr);
}

/* ----------------------------------------------------- locks, logging -- */

/* One thread: a mutex has nothing to do but be balanced. */
void mutex_init(struct mutex *m, const char *name)
{
    memset(m, 0, sizeof *m);
    m->name = name;
}

void mutex_lock(struct mutex *m)       { (void)m; }
void mutex_unlock(struct mutex *m)     { (void)m; }
bool mutex_trylock(struct mutex *m)    { (void)m; return true; }
bool mutex_is_held_by_me(struct mutex *m) { (void)m; return true; }

/* One thread: msc.c records which thread runs a stick (K1313) and asks
 * whether it is that thread. The fuzzer runs everything on its one thread,
 * so one fixed, never-dereferenced address stands for it. */
struct thread *thread_current(void)
{
    static char the_only_thread;
    return (struct thread *)&the_only_thread;
}

void klog(enum klog_level level, const char *format, ...)
{
    (void)level;
    static int verbose = -1;
    if (verbose < 0)
        verbose = getenv("FUZZ_VERBOSE") != NULL;
    if (!verbose)
        return;
    va_list args;
    va_start(args, format);
    vfprintf(stderr, format, args);
    va_end(args);
    fputc('\n', stderr);
}

void kprintf(const char *format, ...)
{
    (void)format;
}

/* A kernel panic or failed assertion is a bug the fuzzer must report. */
void panic(const char *format, ...)
{
    va_list args;
    va_start(args, format);
    fprintf(stderr, "KERNEL PANIC: ");
    vfprintf(stderr, format, args);
    fputc('\n', stderr);
    va_end(args);
    abort();
}

/* No bootloader here: no disk is the stick Kovalen started from (weak:
 * fuzz_acpi.c has its own). */
__attribute__((weak)) const struct boot_info *boot_info(void) { return NULL; }

/* ---------------------------------------------------- who, and when -- */

struct cred cred_current(void)
{
    struct cred c;
    memset(&c, 0, sizeof c);            /* root */
    return c;
}

uint32_t account_session_uid(void) { return 1000; }

uint32_t account_home_owner(const char *name, size_t length)
{
    return length == 5 && memcmp(name, "alice", 5) == 0 ? 1000 : 0;
}

/* A fixed time: the same input always does the same thing. */
bool time_now(int64_t *unix_seconds)
{
    *unix_seconds = 1764900000;         /* December 2025 */
    return true;
}

__attribute__((weak)) uint64_t timer_uptime_ms(void)
{
    return 0;
}

/* ptable.c makes random GUIDs for new tables: deterministic here. */
void random_bytes(void *out, size_t size)
{
    static uint32_t state = 12345;
    uint8_t *p = out;
    for (size_t i = 0; i < size; i++) {
        state = state * 1103515245u + 12345u;
        p[i] = (uint8_t)(state >> 16);
    }
}

/* ------------------------------------------------------- file systems -- */

void vfs_filesystem_init(struct filesystem *fs, const struct fs_ops *ops,
                         const char *type, void *data)
{
    memset(fs, 0, sizeof *fs);
    fs->ops = ops;
    fs->type = type;
    fs->data = data;
    mutex_init(&fs->lock, "filesystem");
}

/* ------------------------------------------------------------- disks -- */

/* The driver list (drivers/driver_list.h) only records; nothing to keep. */
void driver_attach(enum driver_id driver, const char *device)
{
    (void)driver;
    (void)device;
}

void driver_detach(enum driver_id driver, const char *device)
{
    (void)driver;
    (void)device;
}

void driver_fail(enum driver_id driver, const char *device, const char *why)
{
    (void)driver;
    (void)device;
    (void)why;
}

/* No program runs here: the file is always free to be emptied (K90). */
int vfs_take_write_access(struct vfs_file *file)
{
    (void)file;
    return 0;
}

void fuzz_disk_init(struct fuzz_disk *d, const char *name, uint8_t *data, size_t size,
                    bool read_only)
{
    memset(d, 0, sizeof *d);
    snprintf(d->dev.name, sizeof d->dev.name, "%s", name);
    d->dev.sectors = size / SECTOR_SIZE;
    d->dev.read_only = read_only;
    d->dev.driver_data = d;
    d->data = data;
    d->size = size;
}

static struct fuzz_disk *disk_of(struct block_device *dev, uint64_t *lba)
{
    while (dev->parent != NULL) {
        *lba += dev->start;
        dev = dev->parent;
    }
    return dev->driver_data;
}

/* The same contract as block.c: the range must lie inside the device. */
static int check_range(const struct block_device *dev, uint64_t lba, size_t count)
{
    if (count == 0)
        return 0;
    if (lba >= dev->sectors || count > dev->sectors - lba)
        return -EINVAL;
    return 0;
}

int block_read(struct block_device *dev, uint64_t lba, size_t count, void *buffer)
{
    int err = check_range(dev, lba, count);
    if (err < 0)
        return err;
    struct fuzz_disk *d = disk_of(dev, &lba);
    if (check_range(&d->dev, lba, count) < 0)
        return -EIO;
    memcpy(buffer, d->data + lba * SECTOR_SIZE, count * SECTOR_SIZE);
    d->reads += count;
    return 0;
}

/* A file's data (block.h, K4): the kernel reads it around its cache for
 * a FILE_FROM_MEDIA file. The fuzzer has no cache and never sets that
 * mode, so it is block_read, and nothing reads "from the media". */
int block_read_file_data(struct block_device *dev, uint64_t lba, size_t count, void *buffer)
{
    return block_read(dev, lba, count, buffer);
}

bool block_reading_from_media(void)
{
    return false;
}

int block_write(struct block_device *dev, uint64_t lba, size_t count, const void *buffer)
{
    int err = check_range(dev, lba, count);
    if (err < 0)
        return err;
    if (dev->read_only)
        return -EROFS;
    struct fuzz_disk *d = disk_of(dev, &lba);
    if (d->dev.read_only) {
        /* A writable partition of a read-only disk would be a bug. */
        panic("write to a read-only disk through %s", dev->name);
    }
    if (check_range(&d->dev, lba, count) < 0)
        return -EIO;
    d->writes += count;
    if (fuzz_write_hook != NULL)
        return fuzz_write_hook(d, lba, count, buffer);
    memcpy(d->data + lba * SECTOR_SIZE, buffer, count * SECTOR_SIZE);
    return 0;
}

int (*fuzz_write_hook)(struct fuzz_disk *d, uint64_t lba, size_t count, const void *buffer);
int (*fuzz_sync_hook)(struct block_device *dev);

int block_read_device(struct block_device *disk, uint64_t lba, size_t count, void *buffer)
{
    return block_read(disk, lba, count, buffer);
}

/* Past the cache: the shim has none, so the same as block_read / write
 * (same checks, the same write hook: a torn write tears these too). */
int block_read_direct(struct block_device *dev, uint64_t lba, size_t count, void *buffer)
{
    return block_read(dev, lba, count, buffer);
}

int block_write_direct(struct block_device *dev, uint64_t lba, size_t count, const void *buffer)
{
    return block_write(dev, lba, count, buffer);
}

int block_sync(struct block_device *dev)
{
    if (fuzz_sync_hook != NULL)
        return fuzz_sync_hook(dev);
    return 0;
}

void block_get_user(struct block_device *dev)
{
    (void)dev;
    fuzz_block_users++;
}

void block_put_user(struct block_device *dev)
{
    (void)dev;
    if (--fuzz_block_users < 0)
        panic("block_put_user without block_get_user");
}

/* The fuzzed disk is never mounted elsewhere: in use only while the code
 * under test holds it (a mount that forgot block_put_user shows up here
 * as "in use" for format and resize, and in the harness's final check).
 * Weak: a harness with devices of its own (fuzz_crypt.c) says which. */
__attribute__((weak)) bool block_in_use(struct block_device *dev)
{
    (void)dev;
    return fuzz_block_users > 0;
}

/* The fuzzed disk is the only one: no second disk can carry the boot
 * disk's id (K1410), so the twin check has nothing to find. Weak, like
 * block_in_use: a harness that links block.c itself gets the real one. */
__attribute__((weak)) void block_boot_mark_check(struct block_device *disk)
{
    (void)disk;
}

/* ----------------------------------------------------- sparse images -- */

/*
 * SPARSE IMAGES
 * The volumes worth fuzzing are megabytes big but mostly zeros, and a
 * mutation that lands in the zeros finds nothing. So an input may be:
 *
 *   "LSPI"  u32 total sectors
 *   then records: u32 first sector, u8 count (1-16), count * 512 bytes
 *
 * Sectors no record mentions are zeros. Mutations then land on the
 * metadata the seed generator kept (boot sectors, FATs, directories, MFT
 * records), and the image is still as big as a real volume.
 */
#define SPARSE_MAX_SECTORS 16384u       /* 8 MiB */

static uint32_t get32(const uint8_t *p)
{
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

bool fuzz_expand_image(const uint8_t *input, size_t size, uint8_t **image, size_t *image_size)
{
    if (size < 8 || memcmp(input, "LSPI", 4) != 0)
        return false;
    uint32_t sectors = get32(input + 4);
    if (sectors == 0)
        sectors = 1;
    if (sectors > SPARSE_MAX_SECTORS)
        sectors = SPARSE_MAX_SECTORS;
    uint8_t *out = calloc(sectors, SECTOR_SIZE);
    if (out == NULL)
        return false;
    size_t p = 8;
    while (p + 5 <= size) {
        uint32_t first = get32(input + p);
        uint32_t count = input[p + 4];
        p += 5;
        if (count == 0 || count > 16)
            count = 1;
        for (uint32_t i = 0; i < count && p < size; i++) {
            size_t n = size - p < SECTOR_SIZE ? size - p : SECTOR_SIZE;
            uint64_t sector = (uint64_t)first + i;
            if (sector < sectors)
                memcpy(out + sector * SECTOR_SIZE, input + p, n);
            p += n;
        }
    }
    *image = out;
    *image_size = (size_t)sectors * SECTOR_SIZE;
    return true;
}
